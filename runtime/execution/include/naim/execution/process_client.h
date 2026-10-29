#pragma once
#include "naim/execution/json.h"
#include <functional>
#include <string>

namespace naim::execution {
// Every part must use the same authenticated owner and retained task binding.
// The exchange must not queue or repeat an offline operation.
using ProcessExchange = std::function<Json(const std::string &, const Json &)>;
Json request_terminal_snapshot(const ProcessExchange &exchange,
                               const std::string &session_id,
                               const std::string &capture_id,
                               std::size_t maximum_bytes = 32ULL * 1024 * 1024,
                               std::size_t history_offset = 0);
} // namespace naim::execution
