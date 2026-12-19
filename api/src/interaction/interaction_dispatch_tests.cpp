#include "naim/api/http/controller_http_server.h"
#include "naim/api/interaction/managed_operations_http_service.h"
#include "naim/control/interaction/interaction_dispatch_identity.h"
#include "naim/control/interaction/interaction_dispatch_queue.h"
#include <atomic>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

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
    threads.emplace_back([&] {
      auto permit = queue.Acquire(InteractionRequestClass::Background,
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
             {{"X-Naim-Request-Class", "background"}}, user) &&
             user.dispatch_class == InteractionRequestClass::Interactive &&
             user.dispatch_timeout_ms == 90000,
         "A user request lost its interactive class or kept an old deadline");
  InteractionRequestContext service;
  service.owner_kind = "external_subject:scoped-service:subject";
  Expect(!ConfigureInteractionDispatch({{"X-Naim-Request-Class", "interactive"},
                                        {"X-Naim-Request-Timeout-Ms", "4000"}},
                                       service) &&
             service.dispatch_class == InteractionRequestClass::Interactive &&
             service.dispatch_timeout_ms == 4000,
         "The trusted request class or remaining budget was lost");
  Expect(!ConfigureInteractionDispatch({{"x-naim-request-class", "orchestrator"}},
                                       service) &&
             service.dispatch_class == InteractionRequestClass::Orchestrator,
         "The orchestrator class was lost");
  Expect(!ConfigureInteractionDispatch({}, service) &&
             service.dispatch_class == InteractionRequestClass::Background,
         "A service request without a class did not become background");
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
  CapacityAndReserve();
  std::cout << "Interaction dispatch: scope, authority, FIFO, fairness, "
               "cancellation, deadline, capacity and bounds passed\n";
  return 0;
}
