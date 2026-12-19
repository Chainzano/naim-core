#include "naim/client/plane_editor.h"

#include <utility>

#include "naim/client/client_refused_error.h"
#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/merge_patch.h"

namespace naim::client {

using nlohmann::json;

PlaneState PlaneEditor::Load(const std::string& plane) const {
  const auto answer = Call({.operation = "planes.get", .arguments = {{"id", plane}}}).Json();
  const auto state = answer.value("desired_state_v2", json());
  const auto generation = answer.value("desired_generation", json());
  if (!state.is_object() || !generation.is_number_integer()) {
    throw ClientTransportError("The controller gave no desired state of the plane.");
  }
  return {.plane = plane, .generation = generation.get<int>(), .desired_state = state};
}

json PlaneEditor::Patch(const PlaneState& state, const json& changed) {
  auto patch = MergePatch::Build(state.desired_state, changed);
  auto result = state.desired_state;
  result.merge_patch(patch);
  if (result != changed) {
    throw ClientRequestError("A field cannot change to null. Remove the field.");
  }
  return patch;
}

PlaneCheck PlaneEditor::Check(const PlaneState& state, const json& patch) const {
  const auto answer = Call({.operation = "planes.validate",
                            .body = json{{"plane_name", state.plane}, {"patch", patch}}})
                          .Json();
  PlaneCheck check{.valid = answer.value("valid", false)};
  for (const auto& error : answer.value("errors", json::array())) {
    check.errors.push_back(error.is_string() ? error.get<std::string>() : error.dump());
  }
  for (const auto& warning : answer.value("warnings", json::array())) {
    check.detaches_data = check.detaches_data || warning.value("detaches_data", false);
    check.warnings.push_back(warning.value("message", ""));
  }
  return check;
}

PlaneSaveResult PlaneEditor::Save(const PlaneState& state, const json& patch) const {
  // A patch replaces a complete list, so it can remove the change of another
  // user. A change of only the selected Skills keeps the generation.
  const auto current =
      Call({.operation = "planes.get", .arguments = {{"id", state.plane}}}).Json();
  if (current.value("desired_state_v2", json()) != state.desired_state) {
    return {};
  }
  auto answer = Call({.operation = "planes.update",
                      .arguments = {{"id", state.plane}},
                      .body = json{{"patch", patch}, {"expected_generation", state.generation}}});
  const bool restart_required = answer.Json().value("restart_required", false);
  return {.saved = true, .restart_required = restart_required, .answer = std::move(answer)};
}

ClientResponse PlaneEditor::Restart(const std::string& plane) const {
  return Call({.operation = "planes.restart", .arguments = {{"id", plane}}});
}

ClientResponse PlaneEditor::Call(const ClientRequest& request) const {
  auto response = client_.Call(request);
  if (!response.Succeeded()) {
    throw ClientRefusedError(std::move(response));
  }
  return response;
}

}  // namespace naim::client
