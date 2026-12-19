#pragma once

#include <map>
#include <optional>
#include <string>

#include "naim/http/mcp_request_identity.h"

namespace naim {

struct HttpRequest {
  std::string method = "GET";
  std::string path = "/";
  std::map<std::string, std::string> headers;
  std::map<std::string, std::string> query_params;
  std::string body;
  std::string remote_address;
  std::string listener_host;
  std::optional<McpRequestIdentity> mcp_identity;
};

}  // namespace naim
