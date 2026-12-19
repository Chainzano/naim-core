#pragma once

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
};

}  // namespace naim::client
