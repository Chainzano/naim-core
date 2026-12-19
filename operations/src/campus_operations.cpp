#include "naim/operations/campus_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> CampusOperations::List() {
  return {
      {.name = "campus.read",
       .module = "campus",
       .method = "GET",
       .path = "/api/v1/campus",
       .description = "Read the snapshot of all plane offices.",
       .scopes = {"controller:read"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.inbox.list",
       .module = "campus",
       .method = "GET",
       .path = "/api/v1/campus/inbox",
       .description = "List the open approvals and questions of all offices.",
       .scopes = {"controller:read"},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.inbox.approve",
       .module = "campus",
       .method = "POST",
       .path = "/api/v1/campus/inbox/approvals",
       .description = "Decide approvals.",
       .apply = true,
       .body = true,
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "campus.inbox.answer",
       .module = "campus",
       .method = "POST",
       .path = "/api/v1/campus/inbox/answers",
       .description = "Answer questions.",
       .apply = true,
       .body = true,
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
