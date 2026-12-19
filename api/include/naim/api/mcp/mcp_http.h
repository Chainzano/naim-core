#pragma once
#include "naim/api/http/routed_request.h"
#include "naim/api/mcp/mcp_dispatch.h"
#include "naim/api/settings/control_node_settings.h"
#include "naim/control/auth/auth_support_service.h"
#include <optional>
#include <string>
namespace naim::controller {
// The access keys of MCP clients. McpEndpoint has the tools.
std::optional<HttpResponse> HandleMcpRequest(const std::string &database,
                                             AuthSupportService &auth,
                                             const ControlNodeSettings &settings,
                                             const RoutedRequest &request,
                                             const McpDispatch &dispatch);
} // namespace naim::controller
