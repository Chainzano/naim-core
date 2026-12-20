#include "naim/control/plane/plane_mutation_service.h"

#include <iostream>
#include <set>
#include <vector>

#include "naim/control/plane/plane_state_lock.h"
#include "naim/control/plane/plane_warnings.h"
#include "naim/control/skills/plane_skills_target_resolver.h"
#include "naim/state/desired_state_v2_model_members.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::controller {

namespace {

constexpr int kSkillsRuntimeSyncTimeoutMs = 5000;

void SyncSkillsRuntimeAfterDesiredStateApply(
    const std::string& db_path,
    const naim::DesiredState& desired_state,
    const ControllerNodeNames& nodes) {
  if (!desired_state.skills.has_value() || !desired_state.skills->enabled) {
    return;
  }
  ControllerStore store(db_path);
  store.Initialize();
  const auto plane = store.LoadPlane(desired_state.plane_name);
  if (!plane.has_value() || plane->applied_generation <= 0 || plane->state != "running") {
    return;
  }
  const auto target = PlaneSkillsTargetResolver::ResolvePlaneLocalTarget(desired_state, nodes);
  if (!target.has_value()) {
    return;
  }
  try {
    const auto response = PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        db_path,
        desired_state.plane_name,
        *target,
        "POST",
        "/v1/sync",
        "{}",
        PlaneSkillsTargetResolver::DefaultJsonHeaders(),
        kSkillsRuntimeSyncTimeoutMs).AsAnswer();
    if (response.status_code < 200 || response.status_code >= 300) {
      std::cerr << "[naim-controller] skills runtime sync warning plane="
                << desired_state.plane_name << " status=" << response.status_code
                << "\n";
    }
  } catch (const std::exception& error) {
    std::cerr << "[naim-controller] skills runtime sync warning plane="
              << desired_state.plane_name << " error=" << error.what() << "\n";
  }
}

}  // namespace

PlaneMutationService::PlaneMutationService(Deps deps, const ControllerNodeNames& nodes)
    : deps_(std::move(deps)), nodes_(nodes) {}

void PlaneMutationService::SyncSkillsRuntime(const std::string& db_path,
                                             const naim::DesiredState& desired_state) const {
  if (deps_.enable_runtime_sync_after_apply) {
    SyncSkillsRuntimeAfterDesiredStateApply(db_path, desired_state, nodes_);
  }
}

ControllerActionResult PlaneMutationService::ExecuteUpsertPlaneStateAction(
    const std::string& db_path,
    const std::string& desired_state_json,
    const std::string& artifacts_root,
    const std::optional<std::string>& expected_plane_name,
    const std::string& source_label,
    std::optional<int> expected_generation) const {
  const auto update = ReadPlaneState(desired_state_json, expected_plane_name, source_label);
  const PlaneStateLock lock(db_path, update.state.plane_name);
  return RunControllerActionResult(
      "upsert-plane-state",
      [&](std::ostream& out) {
        const auto& [desired_state, desired_state_v2] = update;
        // The save of the plane checks the plane. A refusal of one of its
        // models must also come before that save.
        CheckModelMembers(db_path, desired_state_v2, artifacts_root);
        const int result = deps_.apply_desired_state(
            out,
            db_path,
            desired_state,
            artifacts_root,
            source_label,
            expected_generation);
        if (result != 0) {
          return result;
        }
        const int members_result = ApplyModelMembers(
            out,
            db_path,
            desired_state_v2,
            artifacts_root,
            source_label);
        if (members_result != 0) {
          return members_result;
        }
        if (deps_.enable_runtime_sync_after_apply) {
          SyncSkillsRuntimeAfterDesiredStateApply(db_path, desired_state, nodes_);
        }
        return result;
      });
}

void PlaneMutationService::CheckModelMembers(const std::string& db_path,
                                             const nlohmann::json& parent_v2,
                                             const std::string& artifacts_root) const {
  for (const auto& member : ModelMembers(parent_v2)) {
    if (!IsStored(db_path, member)) {
      deps_.check_desired_state(db_path, member, artifacts_root);
    }
  }
}

nlohmann::json PlaneMutationService::ValidatePlaneState(
    const std::string& db_path,
    const std::string& desired_state_json,
    const std::string& artifacts_root,
    const std::optional<std::string>& expected_plane_name,
    const std::string& source_label) const {
  auto errors = nlohmann::json::array();
  auto warnings = nlohmann::json::array();
  try {
    const auto update = ReadPlaneState(desired_state_json, expected_plane_name, source_label);
    ControllerStore store(db_path);
    store.Initialize();
    warnings = PlaneWarnings::Of(
        store.LoadDesiredState(update.state.plane_name), update.state, update.state_v2);
    deps_.check_desired_state(db_path, update.state, artifacts_root);
    CheckModelMembers(db_path, update.state_v2, artifacts_root);
  } catch (const std::exception& error) {
    errors.push_back(error.what());
  }
  return {{"valid", errors.empty()}, {"errors", errors}, {"warnings", warnings}};
}

PlaneMutationService::PlaneStateUpdate PlaneMutationService::ReadPlaneState(
    const std::string& desired_state_json,
    const std::optional<std::string>& expected_plane_name,
    const std::string& source_label) {
  // This step reads only the desired state, so each error is an error in it.
  try {
    return ParsePlaneState(desired_state_json, expected_plane_name, source_label);
  } catch (const std::exception& error) {
    throw naim::PlaneRequestRefused(error.what());
  }
}

PlaneMutationService::PlaneStateUpdate PlaneMutationService::ParsePlaneState(
    const std::string& desired_state_json,
    const std::optional<std::string>& expected_plane_name,
    const std::string& source_label) {
  PlaneStateUpdate update;
  update.state_v2 = nlohmann::json::parse(desired_state_json);
  if (source_label == "api/v2" || update.state_v2.value("version", 0) == 2) {
    update.state = naim::DesiredStateV2Renderer::Render(update.state_v2);
  } else {
    update.state = naim::DeserializeDesiredStateJson(desired_state_json);
    update.state_v2 = nlohmann::json::parse(naim::SerializeDesiredStateV2Json(update.state));
  }
  naim::DesiredStateV2Validator::RequirePlaneMode(update.state_v2);
  if (expected_plane_name.has_value() && update.state.plane_name != *expected_plane_name) {
    throw std::runtime_error(
        "plane name mismatch: expected '" + *expected_plane_name +
        "' but payload contains '" + update.state.plane_name + "'");
  }
  if (!update.state.parent_plane.empty()) {
    throw std::runtime_error(
        "plane '" + update.state.plane_name + "' is a model of plane '" +
        update.state.parent_plane + "'; change the models of that plane instead");
  }
  return update;
}

std::vector<naim::DesiredState> PlaneMutationService::ModelMembers(
    const nlohmann::json& parent_v2) {
  std::vector<naim::DesiredState> members;
  for (const auto& member_v2 : naim::DeriveModelMemberDesiredStatesV2(parent_v2)) {
    members.push_back(naim::DesiredStateV2Renderer::Render(member_v2));
  }
  return members;
}

bool PlaneMutationService::IsStored(const std::string& db_path,
                                    const naim::DesiredState& desired_state) {
  ControllerStore store(db_path);
  store.Initialize();
  const auto stored = store.LoadDesiredState(desired_state.plane_name);
  return stored.has_value() &&
         nlohmann::json::parse(naim::SerializeDesiredStateV2Json(*stored)) ==
             nlohmann::json::parse(naim::SerializeDesiredStateV2Json(desired_state));
}

int PlaneMutationService::ApplyModelMembers(std::ostream& out,
                                            const std::string& db_path,
                                            const nlohmann::json& parent_v2,
                                            const std::string& artifacts_root,
                                            const std::string& source_label) const {
  const auto parent_name = parent_v2.at("plane_name").get<std::string>();
  std::set<std::string> listed;
  for (const auto& member : ModelMembers(parent_v2)) {
    listed.insert(member.plane_name);
    // An unchanged member keeps its generation, so a restart of the parent
    // does not restart its models.
    if (IsStored(db_path, member)) {
      continue;
    }
    const int result = deps_.apply_desired_state(
        out, db_path, member, artifacts_root, source_label, std::nullopt);
    if (result != 0) {
      return result;
    }
  }
  std::vector<std::string> removed;
  {
    ControllerStore store(db_path);
    store.Initialize();
    for (const auto& state : store.LoadDesiredStates()) {
      if (state.parent_plane == parent_name && !listed.contains(state.plane_name)) {
        removed.push_back(state.plane_name);
      }
    }
  }
  if (!removed.empty()) {
    const PlaneService plane_service = deps_.make_plane_service(db_path);
    for (const auto& member : removed) {
      const int result = plane_service.DeletePlane(out, member);
      if (result != 0) {
        return result;
      }
    }
  }
  return 0;
}

bool PlaneMutationService::RestartRequired(const std::string& db_path,
                                           const std::string& plane_name) {
  ControllerStore store(db_path);
  store.Initialize();
  const auto plane = store.LoadPlane(plane_name);
  return plane.has_value() && plane->state == "running" &&
         plane->applied_generation < plane->generation;
}

ControllerActionResult PlaneMutationService::ExecuteStartPlaneAction(
    const std::string& db_path,
    const std::string& plane_name) const {
  PlaneService plane_service = deps_.make_plane_service(db_path);
  return RunControllerActionResult(
      "start-plane",
      [&](std::ostream& out) { return plane_service.StartPlane(out, plane_name); });
}

ControllerActionResult PlaneMutationService::ExecuteStopPlaneAction(
    const std::string& db_path,
    const std::string& plane_name) const {
  PlaneService plane_service = deps_.make_plane_service(db_path);
  return RunControllerActionResult(
      "stop-plane",
      [&](std::ostream& out) { return plane_service.StopPlane(out, plane_name); });
}

ControllerActionResult PlaneMutationService::ExecuteRestartPlaneAction(
    const std::string& db_path,
    const std::string& plane_name) const {
  PlaneService plane_service = deps_.make_plane_service(db_path);
  return RunControllerActionResult(
      "restart-plane",
      [&](std::ostream& out) { return plane_service.RestartPlane(out, plane_name); });
}

ControllerActionResult PlaneMutationService::ExecuteDeletePlaneAction(
    const std::string& db_path,
    const std::string& plane_name) const {
  PlaneService plane_service = deps_.make_plane_service(db_path);
  return RunControllerActionResult(
      "delete-plane",
      [&](std::ostream& out) { return plane_service.DeletePlane(out, plane_name); });
}

}  // namespace naim::controller
