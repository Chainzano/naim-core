#include "naim/operations/bundle_operations.h"

#include "naim/operations/mcp_exclusion.h"
#include "naim/operations/query_fields.h"

namespace naim::operations {

std::vector<Operation> BundleOperations::List() {
  return {
      {.name = "bundles.validate",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/validate",
       .description = "Check a plane bundle.",
       .query = {QueryFields::Bundle()},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.preview",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/preview",
       .description = "Show what a plane bundle changes.",
       .query = {QueryFields::Bundle(),
                 QueryFields::Node()},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.plan",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/plan",
       .description = "Compare a plane bundle with the stored plane.",
       .query = {QueryFields::Bundle()},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.host-plan",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/host-plan",
       .description = "List the changes on each node for a plane bundle.",
       .query = {QueryFields::Bundle(),
                 QueryFields::Node(),
                 QueryFields::ArtifactsRoot()},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.import",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/import",
       .description = "Store a plane bundle.",
       .apply = true,
       .query = {QueryFields::Bundle()},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "bundles.apply",
       .module = "bundles",
       .method = "POST",
       .path = "/api/v1/bundles/apply",
       .description = "Store a plane bundle and create its assignments.",
       .apply = true,
       .query = {QueryFields::Bundle(),
                 QueryFields::ArtifactsRoot()},
       .mcp_exclusion = McpExclusion::kNoModule},
  };
}

}  // namespace naim::operations
