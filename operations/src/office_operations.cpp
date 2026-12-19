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
       .query = {OperationField::Optional("after", "integer", "Only events after this event.")},
       .scopes = {"plane:access", "agents:invoke"},
       .stream = true,
       .last_event = "office.error",
       .mcp_exclusion = McpExclusion::kStream},
      {.name = "office.forward",
       .module = "office",
       .method = "*",
       .path = "/api/v1/planes/{id}/office/{path*}",
       .description = "Send a request to the office of a plane.",
       .apply = true,
       .body = true,
       .body_required = false,
       .scopes = {"plane:access", "agents:invoke"},
       .mcp_exclusion = McpExclusion::kForwarded},
      {.name = "office.policy.allow.add",
       .module = "office",
       .method = "POST",
       .path = "/api/v1/planes/{id}/office-policy/allow",
       .description = "Add a rule to the dangerous actions that the office of a plane does "
                      "without a person. The office uses it after the next start of the plane.",
       .apply = true,
       .body = true,
       .fields = {OperationField::Required("tool", "string", "The name of the tool."),
                  OperationField::Required("arguments", "object",
                                           "For each argument: an array of the permitted texts.")},
       .scopes = {"planes:write"},
       .mcp_exclusion = McpExclusion::kConfirmation},
      {.name = "office.workorder.update",
       .module = "planes",
       .method = "PUT",
       .path = "/api/v1/planes/{id}/office-workorder",
       .description = "Set the fixed agents of office roles and the agent limits of a plane. "
                      "Fields that the body does not name stay. The office uses the change after "
                      "the next start of the plane.",
       .apply = true,
       .body = true,
       .fields = {{.name = "agents",
                   .type = "object",
                   .help = "Role name to number of agents, 0 to 16. 0: the office starts agents "
                           "when tasks wait. Example: {\"researcher\":2}.",
                   .required = false},
                  {.name = "max_agents",
                   .type = "integer",
                   .help = "The largest number of agents, 1 to 32.",
                   .required = false},
                  {.name = "max_active_workers",
                   .type = "integer",
                   .help = "The largest number of agents that work at the same time, 1 to 16. "
                           "Not more than max_agents.",
                   .required = false}},
       .scopes = {"planes:write"}},
  };
}

}  // namespace naim::operations
