#include "naim/operations/storage_operations.h"

namespace naim::operations {

std::vector<Operation> StorageOperations::List() {
  return {
      {.name = "storage.resources",
       .module = "storage",
       .method = "GET",
       .path = "/api/v1/training/resources",
       .description = "Datasets and storage nodes; no local path is required.",
       .scopes = {"controller:read"}},
      {.name = "storage.browse",
       .module = "storage",
       .method = "POST",
       .path = "/api/v1/training/storage/browse",
       .description = "Request a managed storage directory listing.",
       .body = true,
       .fields = {{.name = "node_name",
                   .type = "string",
                   .help = "Registered storage node from storage.resources."},
                  {.name = "relative_path",
                   .type = "string",
                   .help = "Directory relative to the managed storage root.",
                   .required = false},
                  OperationField::Optional("cursor", "string", "The next page of a listing.")},
       .scopes = {"training:write"}},
      {.name = "storage.listing",
       .module = "storage",
       .method = "GET",
       .path = "/api/v1/training/storage/browse/{id}",
       .description = "Read a requested storage listing.",
       .scopes = {"controller:read"}},
  };
}

}  // namespace naim::operations
