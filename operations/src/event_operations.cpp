#include "naim/operations/event_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> EventOperations::List() {
  return {
      {.name = "events.list",
       .module = "events",
       .method = "GET",
       .path = "/api/v1/events",
       .description = "System events after a cursor.",
       .scopes = {"controller:read"}},
      {.name = "events.stream",
       .module = "events",
       .method = "GET",
       .path = "/api/v1/events/stream",
       .description = "Stream the event log.",
       .scopes = {"controller:read"},
       .stream = true,
       .mcp_exclusion = McpExclusion::kStream},
  };
}

}  // namespace naim::operations
