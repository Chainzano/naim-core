#include "naim/execution/process_client.h"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace {
void expect(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <class F> void rejects(F action) {
  bool refused = false;
  try {
    action();
  } catch (const std::exception &) {
    refused = true;
  }
  expect(refused, "Invalid or cancelled process observation was accepted");
}
const std::string session = "retained-session-0001";
Json response(bool live = true) {
  return {{"status", "ok"},
          {"waitTimedOut", live},
          {"session",
           {{"sessionId", session},
            {"operationId", "original-launch"},
            {"taskId", "private-task"},
            {"ownerScope", "original-scope"},
            {"disposition", live ? "live" : "finished"}}}};
}
} // namespace
int main() try {
  std::size_t calls = 0;
  ProcessExchange complete = [&](const std::string &operation,
                                 const Json &request) {
    expect(operation == "process_wait" && request.at("sessionId") == session,
           "Observation issued an effect or selected another session");
    const auto wait = request.at("timeoutMs").get<int>();
    expect(wait >= 0 && wait <= 5, "Observation exceeded its owner slice");
    std::this_thread::sleep_for(std::chrono::milliseconds(wait));
    return response(++calls < 2);
  };
  auto result = wait_for_process(complete, session, 5s, {}, 5ms);
  expect(calls == 2 && result.at("session").at("disposition") == "finished" &&
             result.at("waitObservation").at("reason") == "state_not_live",
         "A bounded wait restarted work or returned before the observed state "
         "change");
  calls = 0;
  ProcessExchange live = [&](const std::string &operation,
                             const Json &request) {
    expect(operation == "process_wait" && request.at("sessionId") == session,
           "A timeout issued a process effect");
    ++calls;
    std::this_thread::sleep_for(
        std::chrono::milliseconds(request.at("timeoutMs").get<int>()));
    return response();
  };
  result = wait_for_process(live, session, 12ms, {}, 5ms);
  expect(calls >= 1 && result.at("waitObservation").at("elapsedMs") >= 12 &&
             result.at("waitTimedOut") == true &&
             result.at("session").at("disposition") == "live" &&
             result.at("waitObservation").at("timedOut") == true &&
             result.at("waitObservation").at("reason") == "timeout",
         "Observation timeout was treated as process completion");
  calls = 0;
  result = wait_for_process(live, session, 0ms, {}, 5ms);
  expect(calls == 1 && result.at("waitTimedOut") == true,
         "A zero-duration observation was not immediate");
  calls = 0;
  result = wait_for_process(
      [&](const auto &, const auto &) {
        ++calls;
        return response();
      },
      session, 1s, {}, 5ms);
  expect(calls == 1 && result.at("waitObservation").at("reason") ==
                           "owner_returned_early",
         "An early live response caused a busy observation loop");
  calls = 0;
  const Json error{{"status", "error"},
                   {"code", "owner_policy_changed"},
                   {"message", "Exact cause"}};
  result = wait_for_process(
      [&](const auto &, const auto &) {
        ++calls;
        return error;
      },
      session, 1s);
  expect(calls == 1 && result.at("code") == error.at("code") &&
             result.at("message") == error.at("message"),
         "An owner error was hidden or retried");
  std::stop_source stop;
  stop.request_stop();
  calls = 0;
  rejects([&] { wait_for_process(live, session, 1s, stop.get_token()); });
  expect(calls == 0, "A cancelled observation reached its owner");
  std::stop_source mid_wait;
  calls = 0;
  rejects([&] {
    wait_for_process(
        [&](const auto &, const auto &) {
          ++calls;
          mid_wait.request_stop();
          return response();
        },
        session, 1s, mid_wait.get_token());
  });
  expect(calls == 1, "Cancellation allowed another owner call");
  calls = 0;
  result = wait_for_process(live, session, 1s, {}, 5ms, [] { return true; });
  expect(calls == 1 &&
             result.at("waitObservation").at("reason") == "caller_yield" &&
             result.at("waitObservation").at("timedOut") == false &&
             result.at("session").at("disposition") == "live",
         "New caller input did not yield a live observation");
  bool pending_input = false;
  calls = 0;
  result = wait_for_process(
      [&](const auto &, const auto &) {
        ++calls;
        std::this_thread::sleep_for(5ms);
        pending_input = true;
        return response();
      },
      session, 5s, {}, 5ms, [&] { return pending_input; });
  expect(calls == 1 &&
             result.at("waitObservation").at("reason") == "caller_yield",
         "Input accepted during observation did not yield to its caller");
  calls = 0;
  rejects([&] {
    wait_for_process(
        [&](const auto &, const auto &) {
          std::this_thread::sleep_for(5ms);
          auto state = response();
          if (++calls == 2)
            state["session"]["ownerScope"] = "another-scope";
          return state;
        },
        session, 5s, {}, 5ms);
  });
  expect(calls == 2, "Observation followed a changed process owner scope");
  rejects([&] {
    wait_for_process(
        [&](const auto &, const auto &) {
          auto wrong = response();
          wrong["session"]["sessionId"] = "another-session";
          return wrong;
        },
        session, 1s);
  });
  rejects([&] {
    wait_for_process(
        [&](const auto &, const auto &) {
          auto wrong = response();
          wrong["waitTimedOut"] = false;
          return wrong;
        },
        session, 1s);
  });
  rejects([&] { wait_for_process(live, session, -1ms); });
  rejects([&] { wait_for_process(live, session, 1ms, {}, 0ms); });
  std::cout << "Bounded process observations: stable handle, timeout, "
               "cancellation, source errors and caller yield PASS\n";
  return 0;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
