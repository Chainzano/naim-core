#include "interaction/interaction_dispatch_identity.h"
#include "interaction/interaction_dispatch_policy.h"
#include "interaction/managed_operations_http_service.h"
#include <atomic>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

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
void Ordering(InteractionDispatchMode mode) {
  InteractionDispatchQueue queue(mode);
  std::vector<std::jthread> threads;
  auto running = queue.Acquire(false, Clock::now() + std::chrono::seconds(30));
  std::mutex result_mutex;
  std::vector<std::string> order;
  std::exception_ptr failure;
  const std::vector<std::pair<std::string, bool>> requests{
      {"b1", false}, {"b2", false}, {"i1", true}, {"i2", true},
      {"i3", true},  {"i4", true},  {"i5", true}};
  for (const auto &[id, interactive] : requests) {
    threads.emplace_back([&, id, interactive] {
      try {
        auto permit =
            queue.Acquire(interactive, Clock::now() + std::chrono::seconds(30));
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
  auto running = queue.Acquire(false, Clock::now() + std::chrono::seconds(30));
  std::atomic<bool> cancel = false, cancelled = false;
  std::jthread pending([&] {
    try {
      (void)queue.Acquire(true, Clock::now() + std::chrono::seconds(30), [&] {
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
    (void)queue.Acquire(true, Clock::now() + std::chrono::milliseconds(10));
  } catch (const InteractionDispatchError &error) {
    expired = error.code == "interaction_queue_timeout";
  }
  Expect(expired && queue.Pending() == 0,
         "An expired request retained a ticket");
  std::atomic<unsigned> completed = 0;
  for (unsigned i = 0; i < 32; ++i) {
    threads.emplace_back([&] {
      auto permit =
          queue.Acquire(false, Clock::now() + std::chrono::seconds(30));
      ++completed;
    });
    WaitPending(queue, i + 1);
  }
  bool full = false;
  try {
    (void)queue.Acquire(true, Clock::now() + std::chrono::seconds(1));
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
void IdentityAndPolicy() {
  HttpRequest managed;
  managed.method = "POST";
  managed.path = "/api/v1/planes/synthetic/agents/analysis-a/invoke";
  Expect(ManagedOperationsHttpService::IsInvocation(managed),
         "Managed model work lost disconnect cancellation");
  managed.path = "/api/v1/planes/synthetic/agents/operator-a/policies/draft";
  Expect(ManagedOperationsHttpService::IsInvocation(managed),
         "Policy drafting lost disconnect cancellation");
  for (const auto* path : {"/api/v1/planes/synthetic/agents/a/other/invoke",
                           "/api/v1/planes/synthetic/agents/invoke",
                           "/api/v1/planes/synthetic/agents/a/policies/active",
                           "/api/v1/planes/synthetic/agents//invoke"}) {
    managed.path = path;
    Expect(!ManagedOperationsHttpService::IsInvocation(managed),
           "Managed cancellation admitted an invalid or unrelated route");
  }
  Expect(InteractionDispatchJsonPlane(
             "POST", "/api/v1/planes/synthetic/interaction/chat/completions") ==
             "synthetic",
         "The JSON model route lost its cancellation scope");
  for (const auto *path :
       {"/api/v1/planes/synthetic/interaction/chat/completions/prepare",
        "/api/v1/planes/synthetic/interaction/chat/completions/stream",
        "/api/v1/planes/synthetic/other/interaction/chat/completions"})
    Expect(!InteractionDispatchJsonPlane("POST", path),
           "Cancellation changed an unrelated route");
  Expect(!InteractionDispatchJsonPlane(
             "GET", "/api/v1/planes/synthetic/interaction/chat/completions"),
         "A read-only route selected model dispatch");
  const auto modes = ParseInteractionDispatchPolicy(
      R"({"maglev-service":"interactive_priority"})");
  Expect(modes.size() == 1 && !modes.contains("other-plane"),
         "Dispatch changed another plane");
  for (const auto &invalid : {"[]", "null", R"({"maglev-service":true})",
                              R"({"maglev-service":"guess"})"}) {
    bool denied = false;
    try {
      (void)ParseInteractionDispatchPolicy(invalid);
    } catch (const std::exception &) {
      denied = true;
    }
    Expect(denied, "Invalid dispatch policy was repaired silently");
  }
  InteractionRequestContext user;
  user.owner_kind = "user";
  user.interactive_dispatch = true;
  user.dispatch_timeout_ms = 1;
  Expect(!ConfigureInteractionDispatch(
             {{"X-Naim-Request-Class", "interactive"}}, user) &&
             !user.interactive_dispatch && user.dispatch_timeout_ms == 90000,
         "An ordinary caller retained priority from a previous request");
  InteractionRequestContext service;
  service.owner_kind = "external_subject:scoped-service:subject";
  Expect(!ConfigureInteractionDispatch({{"X-Naim-Request-Class", "interactive"},
                                        {"X-Naim-Request-Timeout-Ms", "4000"}},
                                       service) &&
             service.interactive_dispatch &&
             service.dispatch_timeout_ms == 4000,
         "The trusted request class or remaining budget was lost");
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
  Ordering(naim::controller::InteractionDispatchMode::Fifo);
  Ordering(naim::controller::InteractionDispatchMode::InteractivePriority);
  CancellationAndBounds();
  std::cout << "Interaction dispatch: scope, authority, FIFO, fairness, "
               "cancellation, deadline and bounds passed\n";
  return 0;
}
