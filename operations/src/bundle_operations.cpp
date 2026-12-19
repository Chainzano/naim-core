#include "naim/operations/bundle_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> BundleOperations::List() {
  return {
      {.name = "bundles.validate",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/validate",
       .description = "Check a plane bundle.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.preview",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/preview",
       .description = "Show what a plane bundle changes.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.plan",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/plan",
       .description = "Compare a plane bundle with the stored plane.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.host-plan",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/host-plan",
       .description = "List the changes on each node for a plane bundle.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.import",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/import",
       .description = "Store a plane bundle.",
       .apply = true,
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.apply",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/apply",
       .description = "Store a plane bundle and create its assignments.",
       .apply = true,
       .mcp_exclusion = McpExclusion::kNoModule},
  };
}

}  // namespace naim::operations
