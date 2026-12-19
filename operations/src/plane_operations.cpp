#include "naim/operations/plane_operations.h"

#include "naim/operations/mcp_exclusion.h"
#include "naim/operations/query_fields.h"

namespace naim::operations {

std::vector<OperationField> PlaneOperations::DesiredStateFields() {
  return {OperationField::Optional("desired_state_v2", "object",
                                   "The plane in the format of planes.schema. Without this field, "
                                   "the body is the desired state; MCP needs the field."),
          OperationField::Optional("desired_state", "object",
                                   "The plane in the old format. Not with desired_state_v2."),
          ExpectedGeneration(), QueryFields::ArtifactsRoot()};
}

OperationField PlaneOperations::ExpectedGeneration() {
  return OperationField::Optional(
      "expected_generation", "integer",
      "desired_generation from planes.get, or 0 if the plane does not exist. If the plane has "
      "another generation, nothing is saved and the answer is 409 generation_conflict. A change "
      "of only the selected Skills keeps the generation.");
}

std::vector<Operation> PlaneOperations::List() {
  return {
      {.name = "planes.list",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes",
       .description = "List planes.",
       .scopes = {"controller:read"}},
      {.name = "planes.read",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes/{id}/dashboard",
       .description = "Plane state and resources.",
       .query = {QueryFields::StaleAfter()},
       .scopes = {"controller:read"}},
      {.name = "planes.get",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes/{id}",
       .description = "Plane desired state (desired_state_v2): model, runtime engine, features "
                      "and placement. Credentials are hidden.",
       .scopes = {"controller:read"}},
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
                           "{\"runtime\":{\"engine\":\"vllm\"}}."},
                  ExpectedGeneration()},
       .query = {QueryFields::ArtifactsRoot()},
       .scopes = {"planes:write"}},
      {.name = "planes.create",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes",
       .description = "Create a plane from a desired state.",
       .apply = true,
       .body = true,
       .fields = DesiredStateFields(),
       .scopes = {"planes:write"}},
      {.name = "planes.start",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes/{id}/start",
       .description = "Start a plane.",
       .apply = true,
       .scopes = {"planes:write"}},
      {.name = "planes.stop",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes/{id}/stop",
       .description = "Stop a plane.",
       .apply = true,
       .scopes = {"planes:write"}},
      {.name = "planes.restart",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes/{id}/restart",
       .description = "Stop a plane and start it, so that its saved change applies. A node that "
                      "has the saved state already can keep its containers.",
       .apply = true,
       .scopes = {"planes:write"}},
      // It saves nothing, but it needs the right of planes.update: the answer
      // shows why the controller refuses a change.
      {.name = "planes.validate",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/plane-editor/validation",
       .description = "Check a plane before planes.create or planes.update. Saves nothing. Send "
                      "plane_name with patch for a change, or desired_state_v2 for a new plane. "
                      "The warnings do not refuse a save. detaches_data in a warning: after the "
                      "change, a service does not use its stored data.",
       .apply = true,
       .body = true,
       .fields = {{.name = "plane_name",
                   .type = "string",
                   .help = "The plane to change. Required with patch.",
                   .required = false},
                  {.name = "patch",
                   .type = "object",
                   .help = "JSON merge patch as for planes.update.",
                   .required = false},
                  {.name = "desired_state_v2",
                   .type = "object",
                   .help = "The complete desired state.",
                   .required = false}},
       .scopes = {"planes:write"}},
      {.name = "planes.schema",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/plane-editor/schema",
       .description = "Read the JSON Schema of desired_state_v2: fields, limits, defaults and "
                      "help. planes.validate also checks the rules between fields.",
       .scopes = {"controller:read"}},
      {.name = "planes.template",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/plane-editor/templates/{mode}",
       .description = "Read the desired state for a new plane. The mode is llm or compute. The "
                      "answer names the fields that still need a value. The names with new-plane "
                      "and the node local-hostd are examples. A model is an id or a path of "
                      "the model library.",
       .query = {OperationField::Optional("plane_name", "string", "The name of the new plane."),
                 OperationField::Optional("node", "string", "The execution node of the plane."),
                 OperationField::Optional("model", "string", "The model of an llm plane."),
                 OperationField::Optional("additional_model", "string",
                                          "One more model, for the list models."),
                 OperationField::Optional("voice_listener_model", "string",
                                          "A speech recognition model. It turns on the voice "
                                          "listener."),
                 OperationField::Optional("voice_maker_model", "string",
                                          "A text-to-speech model. It turns on the voice maker.")},
       .scopes = {"controller:read"}},
      {.name = "planes.delete",
       .module = "planes",
       .method = "DELETE",
       .path = "/api/v1/planes/{id}",
       .description = "Delete an unused plane.",
       .apply = true,
       .scopes = {"planes:write"}},
      {.name = "planes.replace",
       .module = "planes",
       .method = "PUT",
       .path = "/api/v1/planes/{id}",
       .description = "Replace the desired state of a plane.",
       .apply = true,
       .body = true,
       .fields = DesiredStateFields(),
       .scopes = {"planes:write"},
       .mcp_exclusion = McpExclusion::kHiddenValues},
      {.name = "planes.state",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/state",
       .description = "Read the desired and the applied state of all planes.",
       .scopes = {"controller:read"}},
      {.name = "planes.service-tokens.issue",
       .module = "planes",
       .method = "POST",
       .path = "/api/v1/planes/{id}/service-tokens/{name}",
       .description = "Replace the token that the plane sends to a service.",
       .apply = true,
       .mcp_exclusion = McpExclusion::kCredentials},
      {.name = "planes.service-tokens.revoke",
       .module = "planes",
       .method = "DELETE",
       .path = "/api/v1/planes/{id}/service-tokens/{name}",
       .description = "Delete the token that the plane sends to a service.",
       .apply = true,
       .mcp_exclusion = McpExclusion::kCredentials},
      {.name = "planes.render.compose",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes/{id}/rendering/compose",
       .description = "Read the Compose files of a plane. They can contain credentials.",
       .query = {QueryFields::Node()},
       .mcp_exclusion = McpExclusion::kCredentials},
      {.name = "planes.render.inference",
       .module = "planes",
       .method = "GET",
       .path = "/api/v1/planes/{id}/rendering/inference",
       .description = "Read the configuration of the inference runtime of a plane.",
       .mcp_exclusion = McpExclusion::kCredentials},
  };
}

}  // namespace naim::operations
