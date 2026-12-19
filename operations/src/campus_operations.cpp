#include "naim/operations/campus_operations.h"

#include "naim/operations/mcp_exclusion.h"
#include "naim/operations/query_fields.h"

namespace naim::operations {

OperationField CampusOperations::Items() {
  return {.name = "items",
          .type = "array",
          .help = "Entries of campus.inbox.list. Each one has a plane and an id.",
          .items = "object"};
}

std::vector<Operation> CampusOperations::List() {
  return {
      {.name = "campus.read",
       .module = "campus",
       .method = "GET",
       .path = "/api/v1/campus",
       .description = "Read the snapshot of all plane offices.",
       .query = {OperationField::Optional("since", "integer",
                                          "Only the changes after this revision."),
                 OperationField::Optional("epoch", "string",
                                          "The epoch of the answer with the revision."),
                 QueryFields::StaleAfter()},
       .scopes = {"controller:read"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.inbox.list",
       .module = "campus",
       .method = "GET",
       .path = "/api/v1/campus/inbox",
       .description = "List the open approvals and questions of all offices.",
       .query = {OperationField::Optional("district", "string", "Only this plane.")},
       .scopes = {"controller:read"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.inbox.approve",
       .module = "campus",
       .method = "POST",
       .path = "/api/v1/campus/inbox/approvals",
       .description = "Decide approvals.",
       .apply = true,
       .body = true,
       .fields = {OperationField::Required("decision", "string", "approve or reject."),
                  Items(),
                  OperationField::Optional("rule", "object",
                                           "The rule of the plane policy that permits a group "
                                           "with high risk.")},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.inbox.answer",
       .module = "campus",
       .method = "POST",
       .path = "/api/v1/campus/inbox/answers",
       .description = "Answer questions.",
       .apply = true,
       .body = true,
       .fields = {Items(),
                  OperationField::Required("text", "string", "The answer.")},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.rollouts.list",
       .module = "campus",
       .method = "GET",
       .path = "/api/v1/campus/rollouts",
       .description = "List campus rollouts.",
       .scopes = {"controller:read"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.rollouts.create",
       .module = "campus",
       .method = "POST",
       .path = "/api/v1/campus/rollouts",
       .description = "Start a campus rollout.",
       .apply = true,
       .body = true,
       .fields = {OperationField::Required("text", "string",
                                           "The task for the office of each plane."),
                  {.name = "planes",
                   .type = "array",
                   .help = "The names of the planes. Each one needs an office.",
                   .items = "string"},
                  OperationField::Optional("wave_percent", "integer",
                                           "The part of the planes in each wave, from 1 to 100. "
                                           "Default: 10."),
                  OperationField::Optional("max_failure_percent", "integer",
                                           "The rollout stops above this part of failed planes, "
                                           "from 0 to 100. Default: 20.")},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.rollouts.control",
       .module = "campus",
       .method = "POST",
       .path = "/api/v1/campus/rollouts/{id}/{action}",
       .description = "Pause, resume or stop a campus rollout.",
       .apply = true,
       .mcp_exclusion = McpExclusion::kNoModule},
  };
}

}  // namespace naim::operations
