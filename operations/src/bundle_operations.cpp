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
       .body = true,
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.preview",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/preview",
       .description = "Show what a plane bundle changes.",
       .body = true,
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.import",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/import",
       .description = "Store a plane bundle.",
       .apply = true,
       .body = true,
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.apply",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/apply",
       .description = "Store a plane bundle and create its assignments.",
       .apply = true,
       .body = true,
       .mcp_exclusion = McpExclusion::kNoModule},
  };
}

}  // namespace naim::operations
