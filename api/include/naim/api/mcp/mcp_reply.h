#pragma once

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The answers of the MCP keys and of the MCP operations.
class McpReply final {
 public:
  static HttpResponse Of(int status, const nlohmann::json& body);
  // The answer for the exception that a catch block handles now.
  static HttpResponse OfCurrentException();
};

}  // namespace naim::controller
