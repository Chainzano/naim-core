#pragma once

#include <optional>
#include <string>

#include "naim/http/mcp_request_identity.h"

namespace naim::controller {

// The credentials that a caller gives with a request. AuthRequestCredentials in
// Naim::Api reads them from the HTTP request.
struct AuthCredentials {
  // The method and the path of the request. The plane runtime token is a
  // credential only on some routes.
  std::string method;
  std::string path;
  // The x-naim-session-token header, the naim.sid cookie and the bearer token
  // of the Authorization header.
  std::optional<std::string> session_header_token;
  std::optional<std::string> session_cookie_token;
  std::optional<std::string> bearer_token;
  // The x-naim-plane-runtime-* headers of a plane runtime.
  std::optional<std::string> plane_runtime_role;
  std::optional<std::string> plane_runtime_plane;
  std::optional<std::string> plane_runtime_instance;
  std::optional<std::string> plane_runtime_node;
  // Set only by the in-process MCP dispatcher.
  std::optional<McpRequestIdentity> mcp_identity;
};

}  // namespace naim::controller
