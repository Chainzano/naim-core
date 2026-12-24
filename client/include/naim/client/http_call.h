#pragma once

#include <chrono>
#include <map>
#include <optional>
#include <string>

namespace naim::client {

// The HTTP request of one operation.
struct HttpCall {
  std::string method;
  // The path and the query.
  std::string target;
  // JSON text.
  std::optional<std::string> body = std::nullopt;
  std::optional<std::chrono::milliseconds> timeout = std::nullopt;
  std::optional<std::string> subject_id = std::nullopt;
  // See operations::Operation::last_event.
  std::string last_event = {};
  // Additional headers for internal callers such as Hostd.
  std::map<std::string, std::string> headers = {};
};

}  // namespace naim::client
