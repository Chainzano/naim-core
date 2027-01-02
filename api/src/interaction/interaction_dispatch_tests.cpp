#include "naim/api/http/controller_http_server.h"
#include "naim/api/interaction/managed_operations_http_service.h"
#include "naim/control/infra/runtime_result.h"
#include "naim/control/interaction/active_device_dispatch.h"
#include "naim/control/interaction/interaction_dispatch_identity.h"
#include "naim/control/interaction/interaction_dispatch_queue.h"
#include "naim/control/interaction/interaction_dispatch_registry.h"
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/sqlite_statement.h"

using naim::HttpRequest;

namespace {
using namespace naim::controller;
using Clock = std::chrono::steady_clock;
void Expect(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
void WaitPending(const InteractionDispatchQueue &queue, std::size_t count) {
  const auto until = Clock::now() + std::chrono::seconds(5);
  while (queue.Pending() != count && Clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  Expect(queue.Pending() == count,
         "Dispatch fixture did not reach its handshake");
}
void BackgroundCanDeclineToWait() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using namespace std::chrono_literals;
  Queue queue(InteractionDispatchMode::InteractivePriority, 1);
  const auto acquire_background = [&] {
    return queue.Acquire(Class::Background, Clock::now() + 200ms, [] {},
                         Queue::BackgroundPolicy::AllowAging, {}, nullptr, {}, true);
  };
  const auto foreground = queue.Acquire(Class::Interactive, Clock::now() + 2s);
  bool deferred = false;
  try {
    (void)acquire_background();
  } catch (const InteractionDispatchError& error) {
    deferred = error.status == 429 && error.code == "interaction_background_deferred";
  }
  Expect(deferred && queue.Pending() == 0 && queue.Active() == 1,
         "An opted-in background call must defer before waiting or changing active work");
  foreground->Release();
  const auto background = acquire_background();
  Expect(background && queue.Pending() == 0 && queue.Active() == 1,
         "An opted-in background call must take an eligible dispatch permit");
}

void CompactNoWaitNeedsQuietAndKeepsSharedCapacity() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  constexpr auto mode = InteractionDispatchMode::InteractivePriority;
  const auto domain = std::make_shared<Queue::Domain>();
  const std::map<std::string, std::vector<std::string>> replicas{
      {"infer-a", {"gpu-a"}}, {"infer-b", {"gpu-b"}}};
  Queue model(mode, 4, domain);
  Queue dialogue(mode, 2, domain);
  Queue covers(mode, 1, domain);
  Queue unrelated(mode, 2, domain);
  model.Configure(mode, 4, {"gpu-a", "gpu-b"}, "owner");
  dialogue.Configure(mode, 2, {"gpu-dialogue"}, "owner");
  covers.Configure(mode, 1, {"gpu-cover"}, "owner", true);
  unrelated.Configure(mode, 2, {"gpu-independent"}, "other");
  Queue::AdmissionCheck compact;
  compact.background_cost_class = 1;
  compact.background_input_tokens_estimate = 1083;
  const auto start = [&](Queue& queue, Queue::DecisionMetrics* metrics = nullptr) {
    return queue.Acquire(Class::Background, Clock::now() + 1s, [] {},
                         Policy::AllowAging, 45s, metrics, compact, true);
  };
  const auto deferred = [&](Queue::DecisionMetrics* metrics = nullptr) {
    try {
      (void)start(model, metrics);
      return false;
    } catch (const InteractionDispatchError& error) {
      return error.status == 429 && error.code == "interaction_background_deferred";
    }
  };

  auto first = start(model);
  auto second = start(model);
  auto neighbor = start(unrelated);
  Expect(first && second && neighbor && model.Active() == 2 &&
             first->ReplicasWithExclusiveWork(replicas).empty() &&
             second->ReplicasWithExclusiveWork(replicas).empty() &&
             first->BindReplica("infer-a", replicas.at("infer-a"), false) &&
             second->BindReplica("infer-a", replicas.at("infer-a"), false),
         "Quiet compact background must share capacity and leave the replicas open");
  first->Release();
  second->Release();
  neighbor->Release();
  Expect(start(model) != nullptr, "Finishing compact work must not start a quiet interval");

  auto cover = covers.Acquire(Class::Background, Clock::now() + 2s, [] {}, Policy::IdleOnly);
  Expect(deferred() && model.Pending() == 0,
         "A cover on another device of the same plane must refuse compact background immediately");
  cover->Release();
  const auto after_cover = Clock::now();
  std::this_thread::sleep_until(after_cover + 4100ms);
  Queue::DecisionMetrics cover_metrics;
  Expect(deferred(&cover_metrics) && cover_metrics.compact_background_quiet &&
             !cover_metrics.isolated_background,
         "The short foreground pause must not end the quiet interval after a cover");
  auto independent_during_pause = start(unrelated);
  auto ordinary = model.Acquire(Class::Background, Clock::now() + 1s, [] {},
                                Policy::AllowAging, {}, nullptr, compact);
  Expect(independent_during_pause && ordinary,
         "The compact quiet interval must not affect another plane or normal background work");
  ordinary->Release();

  auto chat = dialogue.Acquire(Class::Interactive, Clock::now() + 1s);
  Expect(deferred(), "Compact background must stay outside a live foreground turn");
  chat->Release();
  const auto after_chat = Clock::now();
  Queue::DecisionMetrics chat_metrics;
  Expect(deferred(&chat_metrics) && chat_metrics.compact_background_quiet && model.Pending() == 0,
         "The quiet interval must restart when a foreground turn ends");
  std::this_thread::sleep_until(after_cover + 20s + 100ms);
  Expect(deferred(), "A later foreground turn must extend the quiet interval after a cover");
  std::this_thread::sleep_until(after_chat + 20s + 100ms);
  Queue::DecisionMetrics after_deferrals;
  Expect(start(model, &after_deferrals) != nullptr && !after_deferrals.learned_background &&
             !after_deferrals.isolated_background,
         "Quiet deferrals must not register an incomplete run or isolate a later grant");

  auto ordinary_aged = model.Acquire(Class::Background, Clock::now() + 1s, [] {},
                                    Policy::AllowAging, 46s, nullptr, compact);
  ordinary_aged->RecordIncomplete(Clock::now() + 11s);
  ordinary_aged->Release();
  Queue::DecisionMetrics learned_metrics;
  auto compact_after_learning = start(model, &learned_metrics);
  Expect(compact_after_learning && learned_metrics.learned_background &&
             learned_metrics.isolated_background &&
             compact_after_learning->BindReplica("infer-a", replicas.at("infer-a"), false),
         "A genuine incomplete run must retain the learned protection for compact no-wait work");
  const Queue::AdmissionCheck admit_chat{{{"gpu-a"}, {"gpu-b"}}, [] {
    return std::vector<std::string>{};
  }};
  const auto next_chat = model.Acquire(Class::Interactive, Clock::now() + 1s, [] {},
                                       Policy::AllowAging, {}, nullptr, admit_chat);
  Expect(next_chat && next_chat->ReplicasWithExclusiveWork(replicas) ==
                         std::vector<std::string>{"infer-a"} &&
             next_chat->BindReplica("infer-b", replicas.at("infer-b"), false),
         "The learned compact grant must leave an independent replica for chat");
}

void Ordering(InteractionDispatchMode mode) {
  InteractionDispatchQueue queue(mode);
  std::vector<std::jthread> threads;
  auto running = queue.Acquire(InteractionRequestClass::Background,
                               Clock::now() + std::chrono::seconds(30));
  std::mutex result_mutex;
  std::vector<std::string> order;
  std::exception_ptr failure;
  const std::vector<std::pair<std::string, bool>> requests{
      {"b1", false}, {"b2", false}, {"i1", true}, {"i2", true},
      {"i3", true},  {"i4", true},  {"i5", true}};
  for (const auto &[id, interactive] : requests) {
    threads.emplace_back([&, id, interactive] {
      try {
        auto permit = queue.Acquire(interactive
                                        ? InteractionRequestClass::Interactive
                                        : InteractionRequestClass::Background,
                                    Clock::now() + std::chrono::seconds(30));
        std::lock_guard lock(result_mutex);
        order.push_back(id);
      } catch (...) {
        std::lock_guard lock(result_mutex);
        failure = std::current_exception();
      }
    });
    WaitPending(queue, threads.size());
  }
  {
    std::lock_guard lock(result_mutex);
    Expect(order.empty(), "An active generation was preempted");
  }
  running->Release();
  for (auto &thread : threads)
    thread.join();
  if (failure)
    std::rethrow_exception(failure);
  const auto expected =
      mode == InteractionDispatchMode::Fifo
          ? std::vector<std::string>{"b1", "b2", "i1", "i2", "i3", "i4", "i5"}
          : std::vector<std::string>{"i1", "i2", "i3", "b1", "i4", "i5", "b2"};
  Expect(order == expected, "Dispatch lost FIFO or background fairness");
}
void CancellationAndBounds() {
  InteractionDispatchQueue queue(InteractionDispatchMode::InteractivePriority);
  std::vector<std::jthread> threads;
  auto running = queue.Acquire(InteractionRequestClass::Background,
                               Clock::now() + std::chrono::seconds(30));
  std::atomic<bool> cancel = false, cancelled = false;
  std::jthread pending([&] {
    try {
      (void)queue.Acquire(InteractionRequestClass::Interactive,
                          Clock::now() + std::chrono::seconds(30), [&] {
        if (cancel)
          throw std::runtime_error("cancelled");
      });
    } catch (const std::exception &) {
      cancelled = true;
    }
  });
  WaitPending(queue, 1);
  cancel = true;
  pending.join();
  Expect(cancelled && queue.Pending() == 0,
         "Cancellation left a queued generation");
  bool expired = false;
  try {
    (void)queue.Acquire(InteractionRequestClass::Interactive,
                        Clock::now() + std::chrono::milliseconds(10));
  } catch (const InteractionDispatchError &error) {
    expired = error.code == "interaction_queue_timeout";
  }
  Expect(expired && queue.Pending() == 0,
         "An expired request retained a ticket");
  std::atomic<unsigned> completed = 0;
  for (unsigned i = 0; i < 32; ++i) {
    if (i == 31) {
      bool reserved = false;
      try {
        queue.Acquire(InteractionRequestClass::Background,
                      Clock::now() + std::chrono::milliseconds(100));
      } catch (const InteractionDispatchError &error) {
        reserved = error.status == 429;
      }
      Expect(reserved, "A background burst took the last waiting position");
    }
    threads.emplace_back([&, i] {
      const auto kind = i == 31 ? InteractionRequestClass::Interactive
                                : InteractionRequestClass::Background;
      auto permit = queue.Acquire(kind,
                                  Clock::now() + std::chrono::seconds(30));
      ++completed;
    });
    WaitPending(queue, i + 1);
  }
  bool full = false;
  try {
    (void)queue.Acquire(InteractionRequestClass::Interactive,
                        Clock::now() + std::chrono::seconds(1));
  } catch (const InteractionDispatchError &error) {
    full = error.status == 429;
  }
  Expect(full && completed == 0 && queue.Pending() == 32,
         "Dispatch queue has no bound");
  running->Release();
  for (auto &thread : threads)
    thread.join();
  Expect(completed == 32 && queue.Pending() == 0, "Queued work was lost");
}
void CapacityAndReserve() {
  InteractionDispatchQueue queue(InteractionDispatchMode::InteractivePriority, 4);
  const auto deadline = [] { return Clock::now() + std::chrono::seconds(30); };
  std::vector<std::shared_ptr<InteractionDispatchQueue::Permit>> held;
  for (int i = 0; i < 3; ++i)
    held.push_back(queue.Acquire(InteractionRequestClass::Background, deadline()));
  Expect(queue.Active() == 3 && queue.Pending() == 0,
         "Three background generations did not run at the same time");
  std::atomic<bool> fourth_started = false;
  std::jthread fourth([&] {
    auto permit = queue.Acquire(InteractionRequestClass::Orchestrator, deadline());
    fourth_started = true;
  });
  WaitPending(queue, 1);
  Expect(!fourth_started, "Background work used the interactive slot");
  const auto started = Clock::now();
  auto user = queue.Acquire(InteractionRequestClass::Interactive, deadline());
  Expect(user && user->wait_ms() < 1000 &&
             Clock::now() - started < std::chrono::seconds(1) &&
             queue.Active() == 4,
         "An interactive request waited for background work");
  held.front()->Release();
  fourth.join();
  Expect(fourth_started && queue.Pending() == 0,
         "A waiting request did not take a released slot");
  InteractionDispatchQueue fifo(InteractionDispatchMode::Fifo, 2);
  auto first = fifo.Acquire(InteractionRequestClass::Background, deadline());
  auto second = fifo.Acquire(InteractionRequestClass::Background, deadline());
  Expect(fifo.Active() == 2, "A FIFO queue kept a reserved slot");
  InteractionDispatchQueue off(InteractionDispatchMode::Off, 4);
  Expect(!off.Acquire(InteractionRequestClass::Background, deadline()),
         "A disabled queue admitted work");
}
void SharedScheduling() {
  using Class = InteractionRequestClass;
  using namespace std::chrono_literals;
  InteractionDispatchRegistry registry;
  naim::DesiredState state;
  state.plane_name = "office--model-a";
  state.inference.max_num_seqs = 2;
  state.inference.gpu_backend = "cuda";
  naim::InstanceSpec model;
  model.node_name = "node-a";
  model.gpu_device = "0";
  auto router = model;
  router.labels["naim.subrole"] = "aggregator";
  state.instances = {model, router, model};
  const auto primary = registry.ForPlane(state);
  Expect(primary && primary->capacity() == 4, "Gateway counted as a model");
  auto second = state;
  second.plane_name = "other--model-b";
  second.inference.runtime_engine = "vllm";
  const auto shared = registry.ForPlane(second);
  Expect(shared && shared != primary && shared->capacity() == 2,
         "Wrong capacity for a second model");
  auto app = model;
  app.role = naim::InstanceRole::App;
  app.environment["NAIM_APP_NAME"] = "image";
  second.instances.push_back(app);
  const auto images = registry.ForImageApp(second, "image");
  Expect(images && images->capacity() == 1 && !registry.ForImageApp(second, "unknown"),
         "Application identity or capacity lost");
  const auto deadline = [] { return Clock::now() + 2s; };
  const auto blocked = [](const auto& queue) {
    try {
      queue->Acquire(Class::Background, Clock::now() + 40ms);
    } catch (const InteractionDispatchError& error) {
      return error.status == 504 && queue->Pending() == 0;
    }
    return false;
  };
  auto running = primary->Acquire(Class::Interactive, deadline());
  Expect(blocked(shared) && blocked(images), "Shared device ignored a live user");
  auto other = state;
  other.plane_name = "other-device";
  for (auto& instance : other.instances) instance.node_name = "node-b";
  auto independent = registry.ForPlane(other)->Acquire(Class::Background, deadline());
  Expect(independent && independent->wait_ms() < 500, "Independent GPU stalled");

  state.interaction.emplace();
  state.interaction->dispatch = naim::InteractionSettings::Dispatch{"interactive_priority", 1};
  Expect(registry.ForPlane(state) == primary && primary->Active() == 1 &&
             primary->capacity() == 1, "Resize lost an active permit");
  auto waiting = std::async(std::launch::async, [&] {
    return primary->Acquire(Class::Interactive, deadline());
  });
  WaitPending(*primary, 1);
  Expect(primary->Inspect().reason == "capacity", "Missing capacity report");
  running->Release();
  waiting.get()->Release();
  Expect(blocked(images), "Image generation skipped the quiet interval");

  // A deferred background request must not hold the user slot after three grants.
  std::atomic<bool> stop{false};
  auto background = std::async(std::launch::async, [&] {
    try {
      shared->Acquire(Class::Background, deadline(), [&] {
        if (stop) throw std::runtime_error("stop");
      });
    } catch (const std::runtime_error& error) {
      return std::string(error.what()) == "stop";
    }
    return false;
  });
  WaitPending(*shared, 1);
  const auto snapshot = shared->Inspect();
  Expect(snapshot.waiting == 1 && snapshot.reason == "device_or_quiet_interval",
         "Missing device wait report");
  for (int i = 0; i < 5; ++i)
    shared->Acquire(Class::Interactive, deadline())->Release();
  stop = true;
  Expect(background.get() && shared->Pending() == 0, "Cancellation leaked a waiter");

  auto other_app = other;
  app.node_name = "node-b";
  other_app.instances.push_back(app);
  const auto same_device = registry.ForImageApp(other_app, "image");
  Expect(blocked(same_device), "Two background lanes occupied the same GPU");
  independent->Release();
  Expect(same_device->Acquire(Class::Background, deadline()) != nullptr,
         "Released GPU stayed blocked");
  state.interaction->dispatch->mode = "off";
  Expect(!registry.ForPlane(state) && !registry.Find(state.plane_name),
         "Explicit off ignored");
}
void IdleOnlyAndSimultaneousChat() {
  using Class = InteractionRequestClass;
  using Policy = InteractionDispatchQueue::BackgroundPolicy;
  using namespace std::chrono_literals;
  InteractionDispatchQueue idle(InteractionDispatchMode::Fifo);
  auto idle_permit = idle.Acquire(Class::Background, Clock::now() + 2s,
                                 [] {}, Policy::IdleOnly, 60s);
  Expect(idle_permit && idle_permit->wait_ms() >= 60500,
         "Restoring wait time skipped idle-only's initial quiet window");
  idle_permit->Release();

  auto domain = std::make_shared<InteractionDispatchQueue::Domain>();
  InteractionDispatchQueue covers(InteractionDispatchMode::InteractivePriority, 1,
                                  domain, {"gpu-0"});
  InteractionDispatchQueue chat(InteractionDispatchMode::InteractivePriority, 1,
                                domain, {"gpu-0"});
  std::barrier start(3);
  auto cover = std::async(std::launch::async, [&] {
    start.arrive_and_wait();
    return covers.Acquire(Class::Background, Clock::now() + 8s, [] {},
                          Policy::IdleOnly, 60s);
  });
  auto dialog = std::async(std::launch::async, [&] {
    start.arrive_and_wait();
    return chat.Acquire(Class::Interactive, Clock::now() + 2s);
  });
  start.arrive_and_wait();
  auto user = dialog.get();
  const bool cover_waited = cover.wait_for(600ms) == std::future_status::timeout;
  // Release even if the assertion below fails, so the cover future can finish.
  const auto released = Clock::now();
  user->Release();
  auto image = cover.get();
  Expect(cover_waited && image && Clock::now() - released >= 4s,
         "A simultaneous idle-only job ran before the dialog's quiet window");
}
void ReplicaBindingAndPlaneQuietPeriod() {
  using Class = InteractionRequestClass;
  using Policy = InteractionDispatchQueue::BackgroundPolicy;
  using namespace std::chrono_literals;
  const auto domain = std::make_shared<InteractionDispatchQueue::Domain>();
  const auto mode = InteractionDispatchMode::InteractivePriority;
  InteractionDispatchQueue chat(mode, 2, domain, {"gpu-0", "gpu-1"});
  chat.Configure(mode, 2, {"gpu-0", "gpu-1"}, "office");
  InteractionDispatchQueue covers(mode, 1, domain, {"gpu-1"});
  covers.Configure(mode, 1, {"gpu-1"}, "office", true);
  const auto deadline = [] { return Clock::now() + 2s; };
  const auto blocked = [&](Policy policy, std::chrono::milliseconds timeout) {
    try {
      covers.Acquire(Class::Background, Clock::now() + timeout, [] {}, policy);
    } catch (const InteractionDispatchError& error) {
      return error.status == 504 && covers.Pending() == 0;
    }
    return false;
  };
  auto permit = chat.Acquire(Class::Interactive, deadline());
  Expect(!permit->BindReplica("foreign", {"gpu-2"}, false),
         "A reservation acquired devices outside its own pool");
  Expect(permit->BindReplica("a", {"gpu-0"}, false) &&
             permit->BindReplica("a", {"gpu-0"}, false) &&
             !permit->BindReplica("b", {"gpu-1"}, false),
         "A reservation changed replicas after confirmation");
  Expect(blocked(Policy::IdleOnly, 650ms),
         "Plane pause failed while a dialog held a different device");
  covers.Configure(mode, 1, {"gpu-1"}, "office", false);
  auto cover = covers.Acquire(Class::Background, deadline(), [] {}, Policy::IdleOnly);
  Expect(cover && chat.Active() == 1, "The grant still held its unselected replica");
  auto contender = chat.Acquire(Class::Interactive, deadline());
  Expect(!contender->BindReplica("b", {"gpu-1"}, false),
         "A reservation confirmed a GPU with an active idle-only job");
  Expect(contender->BindReplica("a", {"gpu-0"}, false),
         "The unoccupied GPU could not be confirmed");
  permit->Release();
  contender->Release();
  cover->Release();
  Expect(!permit->BindReplica("a", {"gpu-0"}, false),
         "A released reservation could still start work");
  covers.Configure(mode, 1, {"gpu-1"}, "office", true);
  Expect(blocked(Policy::IdleOnly, 650ms),
         "Plane pause skipped the quiet interval after a dialog");
  covers.Configure(mode, 1, {"gpu-1"}, "office", false);
  auto probe = chat.Acquire(Class::Interactive, deadline());
  Expect(probe->BindReplica("a", {"gpu-0"}, true),
         "Shadow reservation rejected a valid replica");
  Expect(blocked(Policy::AllowAging, 80ms),
         "Shadow reservation changed the devices already held");
}
void RegistryReplicaCapabilities() {
  using Class = InteractionRequestClass;
  using namespace std::chrono_literals;
  constexpr auto mode = "NAIM_ADAPTIVE_DISPATCH";
  struct ScopedMode {
    const char* name;
    std::optional<std::string> before;
    static void Set(const char* key, const char* value) {
#ifdef _WIN32
      _putenv_s(key, value ? value : "");
#else
      if (value) setenv(key, value, 1);
      else unsetenv(key);
#endif
    }
    ~ScopedMode() { Set(name, before ? before->c_str() : nullptr); }
  } settings{mode, std::nullopt};
  if (const auto* before = std::getenv(mode)) settings.before = before;
  ScopedMode::Set(mode, "enforce");
  struct TempDb {
    std::filesystem::path dir;
    ~TempDb() {
      std::error_code error;
      std::filesystem::remove_all(dir, error);
    }
  } temp{std::filesystem::temp_directory_path() /
         ("naim-dispatch-bind-" +
          naim::ComputeSha256Hex(naim::RandomTokenBase64(18)).substr(0, 20))};
  const auto db_path = (temp.dir / "controller.sqlite").string();
  naim::ControllerStore db(db_path);
  db.Initialize();
  naim::DesiredState state;
  state.plane_name = "routing-fixture";
  state.plane_shared_disk_name = "routing-fixture-shared";
  state.control_root = "/control";
  state.protected_plane = true;
  state.inference.runtime_engine = "llama.cpp";
  state.inference.enable_prefix_caching = true;
  state.inference.gpu_backend = "cuda";
  state.inference.primary_infer_node = "node-a";
  for (const auto* name : {"node-a", "node-b"}) {
    naim::NodeInventory node;
    node.name = name;
    state.nodes.push_back(node);
  }
  naim::InstanceSpec first;
  first.name = "infer-a";
  first.role = naim::InstanceRole::Infer;
  first.node_name = "node-a";
  first.gpu_device = "0";
  first.plane_name = state.plane_name;
  auto second = first;
  second.name = "infer-b";
  second.node_name = "node-b";
  auto gateway = first;
  gateway.name = "infer-router";
  gateway.labels["naim.subrole"] = "aggregator";
  gateway.environment["NAIM_REPLICA_UPSTREAMS"] = "http://infer-a:8080,http://infer-b:8080";
  state.instances = {gateway, first, second};
  db.ReplaceDesiredState(state, 1);
  db.UpdatePlaneState(state.plane_name, "running");
  db.UpdatePlaneAppliedGeneration(state.plane_name, 1);

  InteractionDispatchRegistry registry;
  const auto queue = registry.ForPlane(state);
  auto with_covers = state;
  for (const auto& model : {first, second}) {
    auto app = model;
    app.role = naim::InstanceRole::App;
    app.name = "cover-" + model.name;
    app.environment["NAIM_APP_NAME"] = app.name;
    with_covers.instances.push_back(app);
  }
  using Policy = InteractionDispatchQueue::BackgroundPolicy;
  const auto cover_a_queue = registry.ForImageApp(with_covers, "cover-infer-a");
  const auto cover_b_queue = registry.ForImageApp(with_covers, "cover-infer-b");
  auto cover_a = cover_a_queue->Acquire(Class::Background, Clock::now() + 2s, [] {}, Policy::IdleOnly);
  auto cover_b = cover_b_queue->Acquire(Class::Background, Clock::now() + 2s, [] {}, Policy::IdleOnly);
  auto contested = queue->Acquire(Class::Interactive, Clock::now() + 2s);
  std::string excluded;
  const auto reserve = [&] {
    return registry.ReserveReplica(contested, state, db_path, 1, Clock::now() + 2s, &excluded);
  };
  try {
    (void)reserve();
    throw std::runtime_error("An all-busy pool could fall back to an occupied device");
  } catch (const InteractionDispatchError& error) {
    Expect(error.code == "dispatch_replica_became_unavailable",
           "An all-busy pool did not return the control flow for a new queue wait");
  }
  auto pending_chat = std::async(std::launch::async, [&] {
    const auto admission = registry.ReplicaAdmission(state, db_path, "pool-availability");
    return queue->Acquire(Class::Interactive, Clock::now() + 2s, [] {},
                          Policy::AllowAging, {}, nullptr, admission);
  });
  WaitPending(*queue, 1);
  const bool waited_for_replica = pending_chat.wait_for(100ms) == std::future_status::timeout;
  cover_a->Release();
  auto available_chat = pending_chat.get();
  Expect(waited_for_replica && available_chat,
         "An interactive request did not wait for an available replica");
  const auto one_free = reserve();
  const std::string nonce(24, 'a');
  const std::string digest(64, 'b');
  Expect(excluded == R"(["infer-b"])" &&
             registry.BindReplica(one_free, state.plane_name, db_path, "infer-b") == 409 &&
             registry.BindReplica(one_free, state.plane_name, db_path, "infer-a", nonce,
                                  digest) == 204,
         "An active cover did not leave the independent replica available");
  cover_b->Release();
  available_chat->Release();
  contested->Release();
  auto permit = queue->Acquire(Class::Interactive, Clock::now() + 2s);
  auto no_cache = state;
  no_cache.inference.enable_prefix_caching = false;
  Expect(!registry.ReserveReplica(permit, no_cache, db_path, 1, Clock::now() + 2s).empty(),
         "A gateway without prefix caching could not reserve an eligible device");
  const auto token = registry.ReserveReplica(permit, state, db_path, 1, Clock::now() + 2s);
  Expect(token.size() == 64, "Managed topology did not produce a capability");
  const auto bind = [&](const std::string& value, const std::string& replica) {
    return registry.BindReplica(value, state.plane_name, db_path, replica, nonce, digest);
  };
  Expect(bind(std::string(64, '0'), "infer-a") == 401 &&
             registry.BindReplica(token, "other-plane", db_path, "infer-a") == 401 &&
             registry.BindReplica(token, state.plane_name, db_path + ".other", "infer-a") == 401 &&
             bind(token, "unmanaged") == 409,
         "A capability admitted an unknown controller, plane or replica");
  std::barrier both(3);
  auto first_bind = std::async(std::launch::async, [&] {
    both.arrive_and_wait();
    return bind(token, "infer-a");
  });
  auto second_bind = std::async(std::launch::async, [&] {
    both.arrive_and_wait();
    return bind(token, "infer-b");
  });
  both.arrive_and_wait();
  const bool selected_a = first_bind.get() == 204;
  const bool selected_b = second_bind.get() == 204;
  const std::string selected = selected_a ? "infer-a" : "infer-b";
  Expect(selected_a != selected_b && bind(token, selected) == 204,
         "Concurrent callbacks did not select exactly one replica");
  const auto claim = [&](InteractionDispatchRegistry& source) {
    return source.ClaimReplica(token, state.plane_name, db_path, selected, nonce, digest);
  };
  db.UpdatePlaneAppliedGeneration(state.plane_name, 2);
  Expect(claim(registry) == 409, "A generation change after bind still authorized inference");
  db.UpdatePlaneAppliedGeneration(state.plane_name, 1);
  Expect(registry.ClaimReplica(token, state.plane_name, db_path, selected, nonce,
                               std::string(64, 'c')) == 409,
         "A claim for a modified body was authorized");
  InteractionDispatchRegistry restarted;
  Expect(claim(restarted) == 409, "A restarted controller accepted an abandoned reservation");
  std::barrier claim_start(3);
  const auto race_claim = [&] {
    claim_start.arrive_and_wait();
    return claim(registry);
  };
  auto first_claim = std::async(std::launch::async, race_claim);
  auto second_claim = std::async(std::launch::async, race_claim);
  claim_start.arrive_and_wait();
  const auto first_status = first_claim.get();
  const auto second_status = second_claim.get();
  Expect((first_status == 204 && second_status == 409) ||
             (first_status == 409 && second_status == 204),
         "Exactly one concurrent claim must succeed");
  Expect(claim(registry) == 409 && claim(restarted) == 409,
         "An accepted reservation could be replayed after its reply was lost");
  sqlite3* handle = nullptr;
  const int opened = sqlite3_open_v2(db_path.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr);
  const std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> session(handle, sqlite3_close_v2);
  Expect(opened == SQLITE_OK, "Could not open the active device fixture");
  naim::SqliteStatement mark_previous_owner(session.get(),
      "UPDATE dispatch_active_devices_v1 SET owner='previous-controller' WHERE executor=?");
  mark_previous_owner.BindText(1, selected);
  mark_previous_owner.StepDone();
  const auto devices = ActiveDeviceDispatch::BlockedDevices(db_path);
  Expect(devices.size() == 1, "A restart did not retain the selected device");
  ActiveDeviceDispatch direct(db_path, state.plane_name, 1, "direct", nullptr, {}, devices);
  bool refused = false;
  try {
    direct.Start();
  } catch (const InteractionDispatchError& error) {
    refused = error.code == "dispatch_device_outcome_pending";
  }
  Expect(refused, "A direct request reused a device from a previous controller");
  ActiveDeviceDispatch::Finish(db_path, state.plane_name, selected, token, nonce,
                               std::string(64, 'c'));
  Expect(ActiveDeviceDispatch::BlockedDevices(db_path) == devices,
         "A completion for a different request released the running device");
  ActiveDeviceDispatch::Finish(db_path, state.plane_name, selected, token, nonce, digest);
  ActiveDeviceDispatch::Finish(db_path, state.plane_name, selected, token, nonce, digest);
  direct.Start();
  direct.Complete();
  Expect(ActiveDeviceDispatch::BlockedDevices(db_path).empty(),
         "An acknowledged completion left the device quarantined");
  for (const int status : {400, 503}) {
    {
      ActiveDeviceDispatch app(db_path, state.plane_name, 1, "app:cover", nullptr, {}, devices);
      app.Start();
      const auto response = RuntimeResult::Answer(naim::HttpResponse{.status_code = status});
      if (response.OutcomeKnown()) app.Complete();
    }
    Expect(ActiveDeviceDispatch::BlockedDevices(db_path).empty(),
           "A complete app validation or busy response quarantined the device");
  }
  {
    ActiveDeviceDispatch orphan(db_path, state.plane_name, 1, "app:cover", nullptr, {}, devices);
    orphan.Start();
  }
  Expect(ActiveDeviceDispatch::BlockedDevices(db_path) == devices,
         "A direct request of unknown outcome did not quarantine its device");
  // The direct executor in this fixture has now stopped. The operation has no
  // callback, so test the operator's confirmed release on the exact lease.
  std::string orphan_id;
  {
    naim::SqliteStatement find(session.get(),
        "SELECT lease_id FROM dispatch_active_devices_v1 WHERE executor='app:cover' AND uncertain=1");
    Expect(find.StepRow(), "The orphan did not retain an operator-visible lease ID");
    orphan_id = reinterpret_cast<const char*>(sqlite3_column_text(find.raw(), 0));
  }
  naim::SqliteStatement confirmed_stop(session.get(),
      "DELETE FROM dispatch_active_devices_v1 WHERE lease_id=?");
  confirmed_stop.BindText(1, orphan_id);
  confirmed_stop.StepDone();
  {
    ActiveDeviceDispatch next(db_path, state.plane_name, 1, "app:cover", nullptr, {}, devices);
    next.Start();
    next.Complete();
  }
  const auto late = registry.ReserveReplica(permit, state, db_path, 1, Clock::now() + 2s);
  Expect(!late.empty() && bind(late, selected) == 204, "Could not prepare the late claim fixture");
  ActiveDeviceDispatch::Finish(db_path, state.plane_name, selected, late, nonce, digest);
  Expect(registry.ClaimReplica(late, state.plane_name, db_path, selected, nonce, digest) == 409,
         "A claim after a terminal receipt started work");
  permit->Release();
  Expect(bind(token, "infer-a") == 401, "A consumed reservation could be rebound");
  auto expired = queue->Acquire(Class::Interactive, Clock::now() + 2s);
  const auto expiring = registry.ReserveReplica(expired, state, db_path, 1, Clock::now() + 50ms);
  Expect(!expiring.empty(), "Could not register the deadline fixture");
  std::this_thread::sleep_for(60ms);
  Expect(bind(expiring, "infer-a") == 409, "An expired capability accepted a callback");
  expired->Release();

  InteractionDispatchRegistry finish_registry;
  const auto model_queue = finish_registry.ForPlane(state);
  const auto cover_queue = finish_registry.ForImageApp(with_covers, "cover-infer-a");
  const auto device_a = InteractionDispatchRegistry::InstanceDevices(
      with_covers, naim::InstanceRole::App, "cover-infer-a");
  InteractionDispatchQueue::AdmissionCheck learned;
  learned.background_cost_class = 3;
  const auto controller_deadline = Clock::now() + 45s;
  auto background = model_queue->Acquire(Class::Background, controller_deadline, [] {},
                                         Policy::AllowAging, 35s, nullptr, learned);
  const auto running = finish_registry.ReserveReplica(
      background, state, db_path, 1, Clock::now() + 2s);
  Expect(finish_registry.BindReplica(running, state.plane_name, db_path, "infer-a",
                                    nonce, digest) == 204,
         "The finish fixture could not bind a background request");
  {
    ActiveDeviceDispatch dispatched(db_path, state.plane_name, 1, "interaction", background,
                                    running);
    dispatched.Start();
    Expect(finish_registry.ClaimReplica(running, state.plane_name, db_path, "infer-a",
                                        nonce, digest) == 204,
           "The finish fixture could not claim a background request");
    // The client budget ends while the accepted model still runs. Its
    // Controller has a longer deadline and receives finish separately.
    std::this_thread::sleep_for(11s);
  }
  Expect(Clock::now() < controller_deadline && model_queue->Active() == 0 &&
             ActiveDeviceDispatch::BlockedDevices(db_path) == device_a,
         "Early stream closure did not retain the running device");
  const auto cover_admission = ActiveDeviceDispatch::WaitForDevices(
      db_path, {device_a}, state.plane_name + "/apps/cover-infer-a", "cover-wait");
  auto pending_cover = std::async(std::launch::async, [&] {
    return cover_queue->Acquire(Class::Background, Clock::now() + 8s, [] {},
                                Policy::IdleOnly, {}, nullptr, cover_admission);
  });
  WaitPending(*cover_queue, 1);
  const bool waited_past_idle = pending_cover.wait_for(650ms) == std::future_status::timeout;
  const auto chat_admission = finish_registry.ReplicaAdmission(state, db_path, "independent-chat");
  auto chat = model_queue->Acquire(Class::Interactive, Clock::now() + 1s, [] {},
                                   Policy::AllowAging, {}, nullptr, chat_admission);
  const auto chat_token = finish_registry.ReserveReplica(
      chat, state, db_path, 1, Clock::now() + 1s, &excluded);
  Expect(!chat_token.empty() && excluded == R"(["infer-a"])",
         "The waiting cover prevented use of the independent replica");
  ActiveDeviceDispatch::Finish(db_path, state.plane_name, "infer-a", running, nonce,
                               std::string(64, 'c'));
  Expect(ActiveDeviceDispatch::BlockedDevices(db_path) == device_a,
         "An unrelated completion released the device held by the background model");
  ActiveDeviceDispatch::Finish(db_path, state.plane_name, "infer-a", running, nonce, digest);
  InteractionDispatchQueue::DecisionMetrics learned_metrics;
  try {
    (void)model_queue->Acquire(Class::Background, Clock::now() + 250ms, [] {},
                               Policy::AllowAging, 31s, &learned_metrics, learned);
    throw std::runtime_error("A similar aged background request ran beside the active chat");
  } catch (const InteractionDispatchError& error) {
    Expect(error.status == 504 && learned_metrics.learned_background,
           "Client closure before the Controller deadline did not teach the cost class");
  }
  chat->Release();
  auto cover = pending_cover.get();
  Expect(cover && waited_past_idle,
         "The idle-only cover did not wait for the matching finish");
  {
    ActiveDeviceDispatch dispatch(db_path, state.plane_name, 1, "app:cover", cover);
    dispatch.Start();
    // A direct app has no authenticated completion after disconnect.
  }
  try {
    (void)cover_queue->Acquire(Class::Background, Clock::now() + 1s, [] {},
                               Policy::IdleOnly, {}, nullptr, cover_admission);
    throw std::runtime_error("The cover used a device with an unknown direct outcome");
  } catch (const InteractionDispatchError& error) {
    Expect(error.status == 503 && error.code == "dispatch_device_outcome_pending",
           "The cover waited for a finish that a direct operation cannot send");
  }
}

void IdleOnlyRechecksSharedActivityAndPendingChat() {
  using Class = InteractionRequestClass;
  using Policy = InteractionDispatchQueue::BackgroundPolicy;
  using namespace std::chrono_literals;
  auto domain = std::make_shared<InteractionDispatchQueue::Domain>();
  InteractionDispatchQueue covers(InteractionDispatchMode::InteractivePriority, 1,
                                  domain, {"gpu-0"});
  InteractionDispatchQueue chat(InteractionDispatchMode::InteractivePriority, 1,
                                domain, {"gpu-1"});
  auto other = chat.Acquire(Class::Orchestrator, Clock::now() + 2s);
  chat.Configure(InteractionDispatchMode::InteractivePriority, 1, {"gpu-0"});
  std::atomic<bool> cancel{false};
  auto waiting = std::async(std::launch::async, [&] {
    try {
      chat.Acquire(Class::Interactive, Clock::now() + 3s, [&] {
        if (cancel) throw std::runtime_error("stop");
      });
    } catch (const std::runtime_error& error) {
      return std::string(error.what()) == "stop";
    }
    return false;
  });
  WaitPending(chat, 1);
  auto cover = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, Clock::now() + 3s, [] {},
                          Policy::IdleOnly);
  });
  const bool blocked_by_waiter = cover.wait_for(600ms) == std::future_status::timeout;
  cancel = true;
  Expect(waiting.get(), "The test could not cancel the pending chat");
  auto image = cover.get();
  Expect(blocked_by_waiter && image, "Idle-only ignored pending chat on the shared GPU");
  image->Release();

  other->Release();
  auto work = chat.Acquire(Class::Orchestrator, Clock::now() + 2s);
  auto after_work = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, Clock::now() + 3s, [] {},
                          Policy::IdleOnly);
  });
  const bool blocked_by_active = after_work.wait_for(600ms) == std::future_status::timeout;
  work->Release();
  const bool quiet = after_work.wait_for(250ms) == std::future_status::timeout;
  Expect(after_work.get() && blocked_by_active && quiet,
         "Idle-only did not restart its quiet window after shared activity");
}

void RestoredWaitKeepsLaneAndDeviceOrder() {
  using Class = InteractionRequestClass;
  using Policy = InteractionDispatchQueue::BackgroundPolicy;
  using namespace std::chrono_literals;
  auto domain = std::make_shared<InteractionDispatchQueue::Domain>();
  InteractionDispatchQueue holder(InteractionDispatchMode::InteractivePriority, 1,
                                  domain, {"gpu-0"});
  InteractionDispatchQueue first(InteractionDispatchMode::InteractivePriority, 1,
                                 domain, {"gpu-0"});
  InteractionDispatchQueue second(InteractionDispatchMode::InteractivePriority, 1,
                                  domain, {"gpu-0"});
  auto active = holder.Acquire(Class::Background, Clock::now() + 3s);
  std::mutex mutex;
  std::vector<std::string> order;
  const auto submit = [&](InteractionDispatchQueue& queue, const char* name,
                          std::chrono::milliseconds prior_wait) {
    return std::async(std::launch::async, [&, name, prior_wait] {
      auto permit = queue.Acquire(Class::Background, Clock::now() + 3s,
                                  [] {}, Policy::AllowAging, prior_wait);
      std::lock_guard lock(mutex);
      order.emplace_back(name);
    });
  };
  auto current = submit(first, "first", 0ms);
  WaitPending(first, 1);
  auto other = submit(second, "second", 0ms);
  WaitPending(second, 1);
  auto restored = submit(first, "restored", 2s);
  WaitPending(first, 2);
  Expect(first.Inspect().oldest_wait_ms >= 2000, "Restored wait time was lost");
  active->Release();
  restored.get();
  current.get();
  other.get();
  Expect(order == std::vector<std::string>{"restored", "first", "second"},
         "The restored ticket lost its place in a lane or shared device");
}

void AgedRequestCollectsSharedDevices() {
  using Class = InteractionRequestClass;
  using Policy = InteractionDispatchQueue::BackgroundPolicy;
  using namespace std::chrono_literals;
  auto domain = std::make_shared<InteractionDispatchQueue::Domain>();
  InteractionDispatchQueue first(InteractionDispatchMode::InteractivePriority, 1,
                                 domain, {"gpu-0"});
  InteractionDispatchQueue second(InteractionDispatchMode::InteractivePriority, 1,
                                  domain, {"gpu-1"});
  InteractionDispatchQueue both(InteractionDispatchMode::InteractivePriority, 1,
                                domain, {"gpu-0", "gpu-1"});
  auto active = first.Acquire(Class::Background, Clock::now() + 2s);
  auto aged = std::async(std::launch::async, [&] {
    return both.Acquire(Class::Background, Clock::now() + 3s, [] {},
                        Policy::AllowAging, 31s);
  });
  WaitPending(both, 1);
  auto younger = std::async(std::launch::async, [&] {
    return second.Acquire(Class::Background, Clock::now() + 3s);
  });
  const bool reserved = younger.wait_for(100ms) == std::future_status::timeout;
  active->Release();
  auto combined = aged.get();
  // Read the result before releasing the two-device permit.
  const bool still_waiting = younger.wait_for(100ms) == std::future_status::timeout;
  combined->Release();
  Expect(younger.get() && reserved && still_waiting,
         "A newer lane starved a background request that had aged on two devices");
}
void SharedDeviceChargesPlaneService() {
  using Class = InteractionRequestClass;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  auto domain = std::make_shared<InteractionDispatchQueue::Domain>();
  InteractionDispatchQueue holder(mode, 1, domain, {"gpu-0"});
  InteractionDispatchQueue first(mode, 1, domain);
  InteractionDispatchQueue second(mode, 1, domain);
  InteractionDispatchQueue independent(mode, 1, domain);
  first.Configure(mode, 1, {"gpu-0"}, "plane-a");
  second.Configure(mode, 1, {"gpu-0"}, "plane-b");
  independent.Configure(mode, 1, {"gpu-1"}, "plane-a");

  const auto deadline = Clock::now() + 3s;
  auto active = holder.Acquire(Class::Background, deadline);
  const auto submit = [&](InteractionDispatchQueue& queue) {
    return std::async(std::launch::async, [&, target = &queue] {
      return target->Acquire(Class::Background, deadline);
    });
  };
  auto first_start = submit(first);
  WaitPending(first, 1);
  auto first_backlog = submit(first);
  WaitPending(first, 2);
  auto second_start = submit(second);
  WaitPending(second, 1);
  auto other_device = independent.Acquire(Class::Background, deadline);
  Expect(other_device != nullptr && other_device->wait_ms() < 250,
         "Shared-device service accounting stalled a separate device");
  other_device->Release();
  active->Release();
  auto first_grant = first_start.get();
  std::this_thread::sleep_for(10ms);
  first_grant->Release();
  auto second_grant = second_start.get();
  const bool first_waited = first_backlog.wait_for(10ms) == std::future_status::timeout;
  second_grant->Release();
  Expect(first_backlog.get() && first_waited,
         "A plane with queued work ran again ahead of another plane's first turn");
}

void LearnedBackgroundDoesNotDrainInteractiveTraffic() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  Queue model(InteractionDispatchMode::InteractivePriority, 3,
              std::make_shared<Queue::Domain>(), {"gpu-0"});
  Queue::AdmissionCheck learned;
  learned.background_cost_class = 2;
  learned.background_input_tokens_estimate = 2794;
  Queue::AdmissionCheck other_class;
  other_class.background_cost_class = 1;
  other_class.background_input_tokens_estimate = 2047;

  auto foreground = model.Acquire(Class::Interactive, Clock::now() + 1s);
  auto long_run = model.Acquire(Class::Background, Clock::now() + 1s, [] {},
                                Policy::AllowAging, 31s, nullptr, learned);
  long_run->RecordIncomplete(Clock::now() + 15s);
  long_run->Release();

  Queue::DecisionMetrics metrics;
  auto aged = std::async(std::launch::async, [&] {
    try {
      (void)model.Acquire(Class::Background, Clock::now() + 1s, [] {},
                          Policy::AllowAging, 46s, &metrics, learned);
      return false;
    } catch (const InteractionDispatchError& error) {
      return error.status == 504;
    }
  });
  WaitPending(model, 1);
  auto next_foreground = model.Acquire(Class::Interactive, Clock::now() + 500ms);
  foreground->Release();
  next_foreground->Release();
  auto lighter = model.Acquire(Class::Background, Clock::now() + 500ms, [] {},
                              Policy::AllowAging, 31s, nullptr, other_class);
  Expect(aged.get() && metrics.learned_background && metrics.waited_for_long_background_quiet &&
             metrics.background_cost_class == 2 && metrics.background_input_tokens_estimate == 2794 &&
             lighter,
         "Aged learned work delayed chat, changed its deadline or ignored quiet time on an unnamed lane");
}

void LongBackgroundYieldsToThePlaneAndThenToCovers() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  const auto domain = std::make_shared<Queue::Domain>();
  Queue model(mode, 4, domain);
  Queue foreground(mode, 2, domain);
  Queue covers(mode, 1, domain);
  model.Configure(mode, 4, {"gpu-0", "gpu-1"}, "shared");
  foreground.Configure(mode, 2, {"gpu-2"}, "shared");
  covers.Configure(mode, 1, {"gpu-1"}, "shared", true);
  auto active_dialog = foreground.Acquire(Class::Interactive, Clock::now() + 1s);
  Queue::AdmissionCheck expensive;
  expensive.exclusive = true;
  expensive.background_cost_class = 3;
  expensive.background_input_tokens_estimate = 6100;
  Queue::DecisionMetrics metrics;
  auto background = std::async(std::launch::async, [&] {
    return model.Acquire(Class::Background, Clock::now() + 32s, [] {},
                         Policy::AllowAging, 31s, &metrics, expensive);
  });
  WaitPending(model, 1);
  auto waiting_cover = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, Clock::now() + 5s, [] {},
                          Policy::IdleOnly, 85s);
  });
  WaitPending(covers, 1);
  const bool background_waited = background.wait_for(100ms) == std::future_status::timeout;
  auto second_dialog = foreground.Acquire(Class::Interactive, Clock::now() + 1s);
  second_dialog->Release();
  active_dialog->Release();
  auto cover = waiting_cover.get();
  const bool cover_first = background.wait_for(100ms) == std::future_status::timeout;
  const auto cover_released_at = Clock::now();
  cover->Release();
  auto long_grant = background.get();
  Expect(background_waited && cover_first && cover && cover->wait_ms() < 90000 &&
             Clock::now() - cover_released_at >= 20s && metrics.waited_for_long_background_quiet &&
             long_grant && metrics.isolated_background && metrics.background_cost_class == 3 &&
             metrics.background_input_tokens_estimate == 6100,
         "Long background ran before the end of the quiet interval after a cover");

  const std::map<std::string, std::vector<std::string>> replicas{
      {"infer-a", {"gpu-0"}}, {"infer-b", {"gpu-1"}}};
  Expect(long_grant->BindReplica("infer-a", replicas.at("infer-a"), false),
         "Long background could not bind a free replica");
  Queue::AdmissionCheck cover_admission{
      {replicas.at("infer-b")}, [] { return std::vector<std::string>{}; }};
  cover_admission.interactive_placements = {replicas.at("infer-a"), replicas.at("infer-b")};
  try {
    (void)covers.Acquire(Class::Background, Clock::now() + 800ms, [] {},
                         Policy::IdleOnly, {}, nullptr, cover_admission);
    throw std::runtime_error("A cover acquired the only replica left for chat");
  } catch (const InteractionDispatchError& error) {
    Expect(error.status == 504, "The cover did not retain its admission deadline");
  }
  try {
    (void)model.Acquire(Class::Background, Clock::now() + 150ms, [] {},
                        Policy::AllowAging, 35s, nullptr, expensive);
    throw std::runtime_error("Another long job entered while the first was running");
  } catch (const InteractionDispatchError& error) {
    Expect(error.status == 504, "The second long job did not retain its admission deadline");
  }
  const Queue::AdmissionCheck admit_chat{
      {replicas.at("infer-a"), replicas.at("infer-b")}, [] { return std::vector<std::string>{}; }};
  auto chat = model.Acquire(Class::Interactive, Clock::now() + 1s, [] {},
                            Policy::AllowAging, {}, nullptr, admit_chat);
  Expect(chat && chat->ReplicasWithExclusiveWork(replicas) == std::vector<std::string>{"infer-a"} &&
             !chat->BindReplica("infer-a", replicas.at("infer-a"), false) &&
             chat->BindReplica("infer-b", replicas.at("infer-b"), false),
         "Running long background failed to preserve the independent replica for chat");
}

void IdleOnlyRetainsAReplicaAfterUnknownBackgroundOutcome() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  Queue covers(InteractionDispatchMode::InteractivePriority, 1,
               std::make_shared<Queue::Domain>(), {"gpu-1"});
  std::atomic<bool> uncertain = true;
  Queue::AdmissionCheck admission{{{"gpu-1"}}, [&] {
                                   return uncertain ? std::vector<std::string>{"gpu-0"}
                                                    : std::vector<std::string>{};
                                 }};
  admission.interactive_placements = {{"gpu-0"}, {"gpu-1"}};
  auto pending = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, Clock::now() + 3s, [] {},
                          Policy::IdleOnly, 87s, nullptr, admission);
  });
  WaitPending(covers, 1);
  const bool preserved = pending.wait_for(650ms) == std::future_status::timeout;
  uncertain = false;
  const auto cover = pending.get();
  Expect(preserved && cover && cover->wait_ms() < 90000,
         "Idle-only work consumed the last candidate before verified completion");
}

void IdleOnlyCanUseAnIndependentDeviceWhileLongBackgroundRuns() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  const auto domain = std::make_shared<Queue::Domain>();
  Queue model(mode, 3, domain);
  Queue covers(mode, 1, domain);
  Queue independent(mode, 1, domain);
  model.Configure(mode, 3, {"gpu-0", "gpu-1", "gpu-2"}, "plane");
  covers.Configure(mode, 1, {"gpu-1"}, "plane", true);
  independent.Configure(mode, 1, {"gpu-3"}, "plane", true);
  Queue::AdmissionCheck long_input;
  long_input.exclusive = true;
  auto background = model.Acquire(Class::Background, Clock::now() + 1s, [] {},
                                   Policy::AllowAging, {}, nullptr, long_input);
  Expect(background->BindReplica("infer-a", {"gpu-0"}, false),
         "The long fixture could not claim a replica");
  Queue::AdmissionCheck independent_admission{{{"gpu-3"}}, [] {
                                              return std::vector<std::string>{};
                                            }};
  independent_admission.interactive_placements = {{"gpu-0"}, {"gpu-1"}, {"gpu-2"}};
  auto independent_image = independent.Acquire(Class::Background, Clock::now() + 2s, [] {},
      Policy::IdleOnly, {}, nullptr, independent_admission);
  Queue::AdmissionCheck third_replica{{{"gpu-1"}}, [] { return std::vector<std::string>{}; }};
  third_replica.interactive_placements = independent_admission.interactive_placements;
  auto cover = covers.Acquire(Class::Background, Clock::now() + 5s, [] {},
                               Policy::IdleOnly, {}, nullptr, third_replica);
  Expect(independent_image && cover,
         "Idle-only work blocked despite a separate device or an available third replica");
}

void PlaneWideIdleOnlyWaitsForQuietAndRefreshesTheLedger() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  const auto domain = std::make_shared<Queue::Domain>();
  Queue model(mode, 2, domain);
  Queue covers(mode, 1, domain);
  Queue independent(mode, 1, domain);
  model.Configure(mode, 2, {"gpu-0", "gpu-1"}, "plane");
  covers.Configure(mode, 1, {"gpu-1"}, "plane", true);
  independent.Configure(mode, 1, {"gpu-2"}, "plane", true);

  std::atomic<bool> device_blocked = false;
  Queue::AdmissionCheck cover_admission{{{"gpu-1"}}, [&] {
                                         return device_blocked ? std::vector<std::string>{"gpu-1"}
                                                               : std::vector<std::string>{};
                                       }};
  cover_admission.interactive_placements = {{"gpu-0"}, {"gpu-1"}};
  const auto deadline = Clock::now() + 7s;
  auto pending = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, deadline, [] {},
                          Policy::IdleOnly, {}, nullptr, cover_admission);
  });
  WaitPending(covers, 1);

  Queue::AdmissionCheck independent_admission{{{"gpu-2"}}, [] {
                                              return std::vector<std::string>{};
                                            }};
  independent_admission.interactive_placements = cover_admission.interactive_placements;
  auto independent_cover = independent.Acquire(Class::Background, Clock::now() + 2s, [] {},
                                                Policy::IdleOnly, {}, nullptr, independent_admission);
  const bool shared_cover_waited = pending.wait_for(150ms) == std::future_status::timeout;
  independent_cover->Release();

  auto chat = model.Acquire(Class::Interactive, Clock::now() + 1s);
  const auto chat_finished = Clock::now();
  chat->Release();
  std::this_thread::sleep_until(chat_finished + 2s);
  device_blocked = true;
  const bool obeyed_new_ledger_state =
      pending.wait_until(chat_finished + 4200ms) == std::future_status::timeout;
  device_blocked = false;
  auto cover = pending.get();
  Expect(shared_cover_waited && chat && obeyed_new_ledger_state && cover && Clock::now() < deadline,
         "A shared cover bypassed the quiet window or failed to admit promptly after a fresh ledger read");
}

void CancelledInteractiveArrivalStillMarksTheOpeningPause() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  const auto domain = std::make_shared<Queue::Domain>();
  Queue model(mode, 2, domain);
  Queue covers(mode, 1, domain);
  model.Configure(mode, 2, {"gpu-0", "gpu-1"}, "plane");
  covers.Configure(mode, 1, {"gpu-1"}, "plane", true);
  Queue::AdmissionCheck admission{{{"gpu-1"}}, [] { return std::vector<std::string>{}; }};
  admission.interactive_placements = {{"gpu-0"}, {"gpu-1"}};

  const auto enqueued = Clock::now();
  auto pending = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, enqueued + 7s, [] {},
                          Policy::IdleOnly, {}, nullptr, admission);
  });
  WaitPending(covers, 1);
  std::this_thread::sleep_until(enqueued + 1s);
  const auto arrival = Clock::now();
  try {
    (void)model.Acquire(Class::Interactive, arrival + 1s, [] {
      throw InteractionDispatchError("fixture_client_closed", 499);
    });
    throw std::runtime_error("The cancelled interactive ticket was granted");
  } catch (const InteractionDispatchError& error) {
    Expect(error.status == 499, "The fixture ticket did not cancel before grant");
  }
  const auto cover = pending.get();
  Expect(cover && Clock::now() >= arrival + 4s,
         "A cancelled incoming dialog did not reset the shared idle-only pause");
}

void PendingCoverKeepsItsFirstPauseBeforeItsLedgerSnapshot() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using Policy = Queue::BackgroundPolicy;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  const auto domain = std::make_shared<Queue::Domain>();
  Queue model(mode, 3, domain, {"gpu-0"});
  Queue covers(mode, 1, domain, {"gpu-0"});
  Queue other_plane(mode, 2, domain, {"gpu-1"});
  std::promise<void> resume_snapshot;
  const auto released = resume_snapshot.get_future().share();
  const Queue::AdmissionCheck cover_admission{{{"gpu-0"}}, [&] {
                                               (void)released.wait_for(1s);
                                               return std::vector<std::string>{};
                                             }};
  auto cover = std::async(std::launch::async, [&] {
    return covers.Acquire(Class::Background, Clock::now() + 2s, [] {},
                          Policy::IdleOnly, 88s, nullptr, cover_admission);
  });
  WaitPending(covers, 1);
  Queue::AdmissionCheck expensive;
  expensive.exclusive = true;
  auto background = std::async(std::launch::async, [&] {
    return model.Acquire(Class::Background, Clock::now() + 3s, [] {},
                         Policy::AllowAging, 35s, nullptr, expensive);
  });
  const bool waited_for_cover = background.wait_for(100ms) == std::future_status::timeout;
  auto independent = std::async(std::launch::async, [&] {
    return other_plane.Acquire(Class::Background, Clock::now() + 1s, [] {},
                               Policy::AllowAging, 35s, nullptr, expensive);
  });
  const bool independent_was_ready = independent.wait_for(150ms) == std::future_status::ready;
  resume_snapshot.set_value();
  auto cover_grant = cover.get();
  const bool cover_first = background.wait_for(100ms) == std::future_status::timeout;
  cover_grant->Release();
  Expect(waited_for_cover && cover_first && independent_was_ready && independent.get() &&
             cover_grant->wait_ms() < 90000,
         "A pending cover lost its pause or delayed long work on an independent device");
  try {
    (void)background.get();
    throw std::runtime_error("Long background started before the idle-only quiet interval ended");
  } catch (const InteractionDispatchError& error) {
    Expect(error.status == 504, "The cover quiet interval changed the original deadline");
  }
}

void DeadlineReplayUsesTheSameStateAndPolicy() {
  using Class = InteractionRequestClass;
  using Queue = InteractionDispatchQueue;
  using namespace std::chrono_literals;
  const auto mode = InteractionDispatchMode::InteractivePriority;
  Queue queue(mode, 1);
  Queue::DecisionMetrics metrics;
  auto held = queue.Acquire(Class::Interactive, Clock::now() + 1s);
  const auto timeout = [&](Queue& target, std::function<void()> before_check) {
    try {
      target.Acquire(Class::Interactive, Clock::now() + 80ms, before_check,
                     Queue::BackgroundPolicy::AllowAging, {}, &metrics);
    } catch (const InteractionDispatchError& error) {
      return error.code == "interaction_queue_timeout";
    }
    return false;
  };
  Expect(timeout(queue, [] {}) && metrics.same_snapshot_eligible == false &&
             metrics.baseline_eligible == false,
         "A capacity denial was reported as eligible in the unchanged snapshot");
  held->Release();
  Expect(timeout(queue, [] { std::this_thread::sleep_for(100ms); }) &&
             metrics.same_snapshot_eligible == true && metrics.baseline_eligible == true,
         "A missed eligible deadline was not identified");

  const auto domain = std::make_shared<Queue::Domain>();
  Queue earlier(mode, 1, domain);
  Queue later(mode, 1, domain);
  earlier.Configure(mode, 1, {"gpu-0"}, "plane-a");
  later.Configure(mode, 1, {"gpu-0"}, "plane-b");
  std::promise<void> early_check;
  auto early_gate = early_check.get_future().share();
  auto first = std::async(std::launch::async, [&] {
    return earlier.Acquire(Class::Interactive, Clock::now() + 2s,
                           [&] { early_gate.wait(); });
  });
  WaitPending(earlier, 1);
  const bool timed_out = timeout(later, [] {});
  early_check.set_value();
  Expect(first.get() && timed_out && metrics.same_snapshot_eligible == false &&
             metrics.baseline_eligible == true,
         "A fair turn given to a competing plane was counted as a false block");

  auto blocks_past_deadline = [&] {
    std::this_thread::sleep_for(100ms);
    queue.Configure(InteractionDispatchMode::Fifo, 1, {});
  };
  Expect(timeout(queue, blocks_past_deadline) && !metrics.same_snapshot_eligible &&
             !metrics.baseline_eligible,
         "Replay classified a snapshot after the queue configuration had changed");
}

void IdentityAndPolicy() {
  HttpRequest managed;
  managed.method = "POST";
  managed.path = "/api/v1/planes/synthetic/agents/analysis-a/invoke";
  Expect(ManagedOperationsHttpService::IsInvocation(RoutedRequest(managed)),
         "Managed model work lost disconnect cancellation");
  managed.path = "/api/v1/planes/synthetic/agents/operator-a/policies/draft";
  Expect(ManagedOperationsHttpService::IsInvocation(RoutedRequest(managed)),
         "Policy drafting lost disconnect cancellation");
  for (const auto* path : {"/api/v1/planes/synthetic/agents/a/other/invoke",
                           "/api/v1/planes/synthetic/agents/invoke",
                           "/api/v1/planes/synthetic/agents/a/policies/active",
                           "/api/v1/planes/synthetic/agents//invoke"}) {
    managed.path = path;
    Expect(!ManagedOperationsHttpService::IsInvocation(RoutedRequest(managed)),
           "Managed cancellation admitted an invalid or unrelated route");
  }
  HttpRequest chat;
  chat.method = "POST";
  chat.path = "/api/v1/planes/synthetic/apps/image/v1/images/generations";
  Expect(ControllerHttpServer::StopsWithClient(RoutedRequest(chat)),
         "Image generation lost disconnect cancellation");
  chat.path = "/api/v1/planes/cold-parent/interaction/chat/completions";
  Expect(ControllerHttpServer::StopsWithClient(RoutedRequest(chat)),
         "Cold parent model requests lost cancellation");
  chat.headers["x-naim-managed-inference"] = "required";
  chat.path = "/api/v1/planes/synthetic/interaction/chat/completions";
  Expect(ControllerHttpServer::StopsWithClient(RoutedRequest(chat)),
         "The JSON model route lost its cancellation scope");
  for (const auto* path : {"/api/v1/planes/synthetic/interaction/chat/completions/prepare",
                           "/api/v1/planes/synthetic/interaction/chat/completions/stream",
                           "/api/v1/planes/synthetic/apps/a/interaction/chat/completions"}) {
    chat.path = path;
    Expect(!ControllerHttpServer::StopsWithClient(RoutedRequest(chat)),
           "Cancellation changed an unrelated route");
  }
  chat.method = "GET";
  chat.path = "/api/v1/planes/synthetic/interaction/chat/completions";
  Expect(!ControllerHttpServer::StopsWithClient(RoutedRequest(chat)),
         "A read-only route selected model dispatch");
  InteractionRequestContext user;
  user.owner_kind = "user";
  user.dispatch_class = InteractionRequestClass::Background;
  user.dispatch_timeout_ms = 1;
  Expect(!ConfigureInteractionDispatch(
             {{"X-Naim-Request-Class", "background"}, {"Prefer", "wait=0"}}, user) &&
             !user.dispatch_no_wait && user.dispatch_class == InteractionRequestClass::Interactive &&
             user.dispatch_timeout_ms == 90000,
         "A user request lost its interactive class or kept an old deadline");
  InteractionRequestContext service;
  service.owner_kind = "external_subject:scoped-service:subject";
  Expect(!ConfigureInteractionDispatch({{"X-Naim-Request-Class", "interactive"},
                                        {"X-Naim-Request-Timeout-Ms", "4000"},
                                        {"Prefer", "wait=0"}},
                                       service) &&
             service.dispatch_class == InteractionRequestClass::Interactive &&
             service.dispatch_timeout_ms == 4000 && !service.dispatch_no_wait,
         "The trusted request class or remaining budget was lost");
  Expect(!ConfigureInteractionDispatch({{"x-naim-request-class", "orchestrator"}},
                                       service) &&
             service.dispatch_class == InteractionRequestClass::Orchestrator,
         "The orchestrator class was lost");
  Expect(!ConfigureInteractionDispatch({{"Prefer", "return=representation, wait=0"}}, service) &&
             service.dispatch_class == InteractionRequestClass::Background && service.dispatch_no_wait,
         "A scoped background request may decline the queue wait");
  Expect(!ConfigureInteractionDispatch({}, service) &&
             service.dispatch_class == InteractionRequestClass::Background && !service.dispatch_no_wait,
         "A background request without an explicit preference must keep normal queueing");
  Expect(ConfigureInteractionDispatch({{"x-naim-request-class", "unknown"}},
                                      service)
             .has_value(),
         "Unknown classes were accepted");
  Expect(ConfigureInteractionDispatch({{"x-naim-request-timeout-ms", "-1"}},
                                      service)
             .has_value(),
         "A negative deadline was accepted");
}
} // namespace
int interaction_dispatch_tests() {
  IdentityAndPolicy();
  BackgroundCanDeclineToWait();
  CompactNoWaitNeedsQuietAndKeepsSharedCapacity();
  SharedScheduling();
  IdleOnlyAndSimultaneousChat();
  ReplicaBindingAndPlaneQuietPeriod();
  RegistryReplicaCapabilities();
  IdleOnlyRechecksSharedActivityAndPendingChat();
  RestoredWaitKeepsLaneAndDeviceOrder();
  AgedRequestCollectsSharedDevices();
  LearnedBackgroundDoesNotDrainInteractiveTraffic();
  LongBackgroundYieldsToThePlaneAndThenToCovers();
  IdleOnlyRetainsAReplicaAfterUnknownBackgroundOutcome();
  IdleOnlyCanUseAnIndependentDeviceWhileLongBackgroundRuns();
  PlaneWideIdleOnlyWaitsForQuietAndRefreshesTheLedger();
  CancelledInteractiveArrivalStillMarksTheOpeningPause();
  PendingCoverKeepsItsFirstPauseBeforeItsLedgerSnapshot();
  SharedDeviceChargesPlaneService();
  DeadlineReplayUsesTheSameStateAndPolicy();
  Ordering(naim::controller::InteractionDispatchMode::Fifo);
  Ordering(naim::controller::InteractionDispatchMode::InteractivePriority);
  CancellationAndBounds();
  CapacityAndReserve();
  std::cout << "Interaction dispatch: scope, authority, FIFO, fairness, "
               "cancellation, deadline, capacity and bounds passed\n";
  return 0;
}
