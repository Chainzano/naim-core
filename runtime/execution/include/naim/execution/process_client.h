#pragma once
#include "naim/execution/json.h"
#include <chrono>
#include <functional>
#include <stop_token>
#include <string>

namespace naim::execution {
// Every part must use the same authenticated owner and retained task binding.
// The exchange must not queue or repeat an offline operation.
using ProcessExchange = std::function<Json(const std::string &, const Json &)>;
// Observe the same session for the requested duration through bounded owner
// waits. No launch, input, stop or recovery effect is issued. Client
// observation metadata describes this wait, not completion of the task.
// waitTimedOut retains the last owner result. waitObservation.timedOut refers
// to the caller duration; a caller yield preserves the observed live state.
Json wait_for_process(
    const ProcessExchange &, const std::string &session_id,
    std::chrono::milliseconds timeout, std::stop_token stop = {},
    std::chrono::milliseconds maximum_slice = std::chrono::seconds(10),
    std::function<bool()> yield_requested = {});
Json request_terminal_snapshot(const ProcessExchange &exchange,
                               const std::string &session_id,
                               const std::string &capture_id,
                               std::size_t maximum_bytes = 32ULL * 1024 * 1024,
                               std::size_t history_offset = 0);
} // namespace naim::execution
