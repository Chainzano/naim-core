#include "naim/operations/event_operations.h"

#include "naim/operations/mcp_exclusion.h"
#include "naim/operations/query_fields.h"

namespace naim::operations {

std::vector<Operation> EventOperations::List() {
  return {
      {.name = "events.list",
       .module = "events",
       .method = "GET",
       .path = "/api/v1/events",
       .description = "System events after a cursor.",
       .query = {QueryFields::Plane(),
                 QueryFields::Node(),
                 QueryFields::Worker(),
                 QueryFields::Category(),
                 OperationField::Optional("limit", "integer",
                                          "The largest number of events. Default: 100.")},
       .scopes = {"controller:read"}},
      {.name = "events.stream",
       .module = "events",
       .method = "GET",
       .path = "/api/v1/events/stream",
       .description = "Stream the event log.",
       .query = {QueryFields::Plane(),
                 QueryFields::Node(),
                 QueryFields::Worker(),
                 QueryFields::Category(),
                 OperationField::Optional("limit", "integer",
                                          "The largest number of events. Default: 100."),
                 OperationField::Optional("since_id", "integer", "Only events after this event.")},
       .stream = true,
       .mcp_exclusion = McpExclusion::kStream},
  };
}

}  // namespace naim::operations
