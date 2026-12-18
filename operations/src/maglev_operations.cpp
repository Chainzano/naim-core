#include "naim/operations/maglev_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> MaglevOperations::List() {
  return {
      {.name = "maglev.devices.list",
       .module = "maglev",
       .method = "GET",
       .path = "/api/v1/maglev/devices",
       .description = "List the Maglev devices of the user.",
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "maglev.devices.register",
       .module = "maglev",
       .method = "POST",
       .path = "/api/v1/maglev/devices/register",
       .description = "Register a Maglev device.",
       .apply = true,
       .body = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "maglev.devices.presence",
       .module = "maglev",
       .method = "POST",
       .path = "/api/v1/maglev/devices/presence",
       .description = "Report that a Maglev device is online.",
       .apply = true,
       .body = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "maglev.devices.activate",
       .module = "maglev",
       .method = "POST",
       .path = "/api/v1/maglev/devices/active",
       .description = "Select the active Maglev device.",
       .apply = true,
       .body = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "maglev.devices.revoke",
       .module = "maglev",
       .method = "POST",
       .path = "/api/v1/maglev/devices/revoke",
       .description = "Revoke a Maglev device.",
       .apply = true,
       .body = true,
       .scopes = {"plane:access"},
       .mcp_exclusion = McpExclusion::kNoModule},
  };
}

}  // namespace naim::operations
