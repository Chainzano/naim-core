#include "naim/control/plane/plane_state_changes.h"

#include <stdexcept>
#include <utility>

#include "naim/control/plane/plane_approval_guard.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::controller {

using nlohmann::json;

PlaneStateChanges::PlaneStateChanges(std::string db_path) : db_path_(std::move(db_path)) {}

PlaneStateChanges::Upsert PlaneStateChanges::Create(const json& body, Author author) const {
  auto upsert = parser_.ParseUpsertRequestBody(body);
  if (author == Author::kMcpKey) {
    PlaneApprovalGuard::Check(db_path_, upsert.desired_state_payload);
  }
  return upsert;
}

std::optional<json> PlaneStateChanges::Patch(const ControllerStateService& state,
                                             const std::string& plane_name,
                                             const std::string& body, Author author) const {
  json current;
  // A damaged stored state is not an error of the request.
  try {
    current = state.BuildPayload(db_path_, plane_name).value("desired_state_v2", json());
  } catch (const std::exception& error) {
    throw std::runtime_error("the stored state of plane '" + plane_name +
                             "' is not readable: " + error.what());
  }
  if (!current.is_object()) {
    return std::nullopt;
  }
  auto patched = parser_.BuildPatchedUpsertBody(
      current, body.empty() ? json::object() : json::parse(body), plane_name);
  if (author == Author::kMcpKey) {
    PlaneApprovalGuard::Check(db_path_, patched.at("desired_state_v2"));
  }
  return patched;
}

PlaneStateChanges::Proposal PlaneStateChanges::Propose(const json& body) const {
  if (!body.is_object() || body.contains("patch") + body.contains("desired_state") +
                                   body.contains("desired_state_v2") != 1) {
    throw std::invalid_argument("the body needs one of patch, desired_state_v2 or desired_state");
  }
  Proposal proposal;
  if (body.contains("plane_name")) {
    proposal.plane_name = body.at("plane_name").get<std::string>();
  }
  if (!body.contains("patch")) {
    proposal.upsert = parser_.ParseUpsertRequestBody(body);
    return proposal;
  }
  if (!proposal.plane_name.has_value()) {
    throw std::invalid_argument("a patch needs plane_name");
  }
  naim::ControllerStore store(db_path_);
  store.Initialize();
  const auto stored = store.LoadDesiredState(*proposal.plane_name);
  if (stored.has_value()) {
    proposal.upsert = parser_.ParseUpsertRequestBody(parser_.BuildPatchedUpsertBody(
        json::parse(naim::SerializeDesiredStateV2Json(*stored)), body, *proposal.plane_name));
  }
  return proposal;
}

}  // namespace naim::controller
