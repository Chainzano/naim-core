#include "naim/operations/plane_operations.h"

namespace naim::operations {

std::vector<Operation> PlaneOperations::List() {
  return {
      {.name = "planes.list",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes",
       .description = "List planes."},
      {.name = "planes.read",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes/{id}/dashboard",
       .description = "Plane state and resources."},
      {.name = "planes.get",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes/{id}",
       .description = "Plane desired state (desired_state_v2): model, runtime engine, features "
                      "and placement. Credentials are hidden."},
      {.name = "planes.update",
       .module = "planes",
       .method = "PATCH",
       .path = "/api/v1/planes/{id}",
       .description = "Change a plane with a JSON merge patch on desired_state_v2. Read "
                      "planes.get first. Hidden credentials stay unchanged.",
       .apply = true,
       .body = true,
       .fields = {{.name = "patch",
                   .type = "object",
                   .help = "JSON merge patch for desired_state_v2 from planes.get. Send only "
                           "changed fields; null removes a field. Example: "
                           "{\"runtime\":{\"engine\":\"vllm\"}}."}}},
      {.name = "planes.create",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes",
       .description = "Create a plane from a desired state.",
       .apply = true,
       .body = true},
      {.name = "planes.start",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes/{id}/start",
       .description = "Start a plane.",
       .apply = true},
      {.name = "planes.stop",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes/{id}/stop",
       .description = "Stop a plane.",
       .apply = true},
      {.name = "planes.delete",
       .module = "planes",
       .method = "DELETE",
       .path = "/api/v1/planes/{id}",
       .description = "Delete an unused plane.",
       .apply = true},
  };
}

}  // namespace naim::operations
