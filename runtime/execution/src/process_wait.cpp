#include "naim/execution/process_client.h"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace naim::execution {
Json wait_for_process(const ProcessExchange &exchange,
                      const std::string &session_id,
                      std::chrono::milliseconds timeout, std::stop_token stop,
                      std::chrono::milliseconds maximum_slice,
                      std::function<bool()> yield_requested) {
  using Clock = std::chrono::steady_clock;
  using Milliseconds = std::chrono::milliseconds;
  if (!exchange || session_id.empty() || timeout < Milliseconds::zero() ||
      timeout >
          std::chrono::duration_cast<Milliseconds>(Clock::duration::max()) ||
      maximum_slice <= Milliseconds::zero() ||
      maximum_slice > std::chrono::seconds(10))
    throw std::invalid_argument(
        "Process observation needs an owner, session and valid wait durations");
  const auto started = Clock::now();
  Json identity;
  std::size_t calls = 0;
  const auto elapsed = [&] {
    return std::chrono::duration_cast<Milliseconds>(Clock::now() - started);
  };
  const auto checked_stop = [&] {
    if (stop.stop_requested())
      throw std::runtime_error("Process observation was cancelled");
  };
  const auto finish = [&](Json result, const char *reason,
                          bool timed_out = false) {
    result["waitObservation"] = {{"requestedMs", timeout.count()},
                                 {"elapsedMs", elapsed().count()},
                                 {"ownerCalls", calls},
                                 {"timedOut", timed_out},
                                 {"reason", reason}};
    return result;
  };
  checked_stop();
  const bool yield_at_start = yield_requested && yield_requested();
  do {
    checked_stop();
    const auto slice =
        yield_at_start ? Milliseconds::zero()
                       : std::min(maximum_slice, std::max(Milliseconds::zero(),
                                                          timeout - elapsed()));
    const auto slice_started = Clock::now();
    auto result = exchange("process_wait", {{"sessionId", session_id},
                                            {"timeoutMs", slice.count()}});
    const auto slice_finished = Clock::now();
    ++calls;
    checked_stop();
    if (!result.is_object() || !result.value("status", Json{}).is_string())
      throw std::runtime_error(
          "The process owner returned an invalid wait response");
    if (result.at("status") == "error")
      return finish(std::move(result), "owner_error");
    if (result.at("status") != "ok" ||
        !result.value("session", Json{}).is_object())
      throw std::runtime_error("The process owner returned no session state");
    const auto &session = result.at("session");
    Json observed = Json::object();
    for (const auto *key :
         {"sessionId", "operationId", "taskId", "ownerScope"}) {
      if (!session.value(key, Json{}).is_string())
        throw std::runtime_error(
            "The process owner returned an incomplete session identity");
      observed[key] = session.at(key);
    }
    if (session.at("sessionId") != session_id ||
        (!identity.is_null() && identity != observed))
      throw std::runtime_error(
          "The process owner changed the retained session identity");
    identity = std::move(observed);
    const auto disposition = session.value("disposition", std::string{});
    if (disposition != "live" && disposition != "finished" &&
        disposition != "interrupted" && disposition != "launch_uncertain" &&
        disposition != "not_started")
      throw std::runtime_error(
          "The process owner returned an invalid session disposition");
    if (!result.value("waitTimedOut", Json{}).is_boolean() ||
        result.at("waitTimedOut") != (disposition == "live"))
      throw std::runtime_error(
          "The process owner returned inconsistent wait state");
    if (disposition != "live")
      return finish(std::move(result), "state_not_live");
    if (yield_at_start || (yield_requested && yield_requested()))
      return finish(std::move(result), "caller_yield");
    if (elapsed() >= timeout)
      return finish(std::move(result), "timeout", true);
    // An early live response is an observation for the caller, not permission
    // to spin on a changing or shorter owner policy.
    if (slice_finished - slice_started < slice)
      return finish(std::move(result), "owner_returned_early");
  } while (true);
}
} // namespace naim::execution
