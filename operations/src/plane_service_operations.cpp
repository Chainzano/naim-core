#include "naim/operations/plane_service_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> PlaneServiceOperations::List() {
  return {
      {.name = "agents.forward",
       .module = "agents",
       .method = "*",
       .path = "/api/v1/planes/{id}/agents/{path*}",
       .description = "Send a request to the managed agents of a plane.",
       .apply = true,
       .scopes = {"agents:invoke",
                  "agents:manage",
                  "policies:draft",
                  "policies:evaluate",
                  "policies:publish",
                  "policies:read"},
       .mcp_exclusion = McpExclusion::kForwarded},
      {.name = "apps.forward",
       .module = "apps",
       .method = "*",
       .path = "/api/v1/planes/{id}/apps/{app_id}/{path*}",
       .description = "Send a request to an app of a plane.",
       .apply = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kForwarded},
      {.name = "browsing.forward",
       .module = "browsing",
       .method = "*",
       .path = "/api/v1/planes/{id}/webgateway/{path*}",
       .description = "Send a request to the WebGateway of a plane.",
       .apply = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kForwarded},
      {.name = "voice.listener.forward",
       .module = "voice",
       .method = "*",
       .path = "/api/v1/planes/{id}/voice-listener/{path*}",
       .description = "Send a request to the voice listener of a plane.",
       .apply = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kForwarded},
      {.name = "voice.maker.forward",
       .module = "voice",
       .method = "*",
       .path = "/api/v1/planes/{id}/voice-maker/{path*}",
       .description = "Send a request to the voice maker of a plane.",
       .apply = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kForwarded},
  };
}

}  // namespace naim::operations
