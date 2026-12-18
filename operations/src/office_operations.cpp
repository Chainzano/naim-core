#include "naim/operations/office_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> OfficeOperations::List() {
  return {
      {.name = "office.stream",
       .module = "office",
       .method = "GET",
       .path = "/api/v1/planes/{id}/office/stream",
       .description = "Stream the events of a plane office.",
       .scopes = {"plane:access", "agents:invoke"},
       .stream = true,
       .mcp_exclusion = McpExclusion::kStream},
      {.name = "office.forward",
       .module = "office",
       .method = "*",
       .path = "/api/v1/planes/{id}/office/{path*}",
       .description = "Send a request to the office of a plane.",
       .apply = true,
       .scopes = {"plane:access", "agents:invoke"},
       .mcp_exclusion = McpExclusion::kForwarded},
  };
}

}  // namespace naim::operations
