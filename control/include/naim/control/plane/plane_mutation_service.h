#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_action.h"
#include "naim/control/plane/plane_service.h"
#include "naim/control/settings/controller_node_names.h"

#include "naim/state/models.h"

namespace naim::controller {

class PlaneMutationService {
 public:
  using ApplyDesiredStateFn = std::function<int(
      std::ostream&,
      const std::string&,
      const naim::DesiredState&,
      const std::string&,
      const std::string&,
      std::optional<int> expected_generation)>;
  // Throws the reason when the controller cannot accept the desired state.
  using CheckDesiredStateFn = std::function<void(
      const std::string& db_path,
      const naim::DesiredState& desired_state,
      const std::string& artifacts_root)>;
  using MakePlaneServiceFn = std::function<PlaneService(const std::string&)>;

  struct Deps {
    ApplyDesiredStateFn apply_desired_state;
    MakePlaneServiceFn make_plane_service;
    CheckDesiredStateFn check_desired_state;
    bool enable_runtime_sync_after_apply = true;
  };

  PlaneMutationService(Deps deps, const ControllerNodeNames& nodes);

  // With an expected generation, the save is refused if another change was
  // saved. 0 means that the plane does not exist.
  // Throws naim::PlaneGenerationConflict.
  ControllerActionResult ExecuteUpsertPlaneStateAction(
      const std::string& db_path,
      const std::string& desired_state_json,
      const std::string& artifacts_root,
      const std::optional<std::string>& expected_plane_name,
      const std::string& source_label,
      std::optional<int> expected_generation = std::nullopt) const;

  // Does the checks of ExecuteUpsertPlaneStateAction and saves nothing. The
  // answer has `valid`, the `errors` of a refusal and the `warnings` (see
  // PlaneWarnings).
  nlohmann::json ValidatePlaneState(
      const std::string& db_path,
      const std::string& desired_state_json,
      const std::string& artifacts_root,
      const std::optional<std::string>& expected_plane_name,
      const std::string& source_label) const;

  // A running plane does not have its saved desired state yet.
  static bool RestartRequired(const std::string& db_path, const std::string& plane_name);

  ControllerActionResult ExecuteStartPlaneAction(
      const std::string& db_path,
      const std::string& plane_name) const;

  ControllerActionResult ExecuteStopPlaneAction(
      const std::string& db_path,
      const std::string& plane_name) const;

  ControllerActionResult ExecuteRestartPlaneAction(
      const std::string& db_path,
      const std::string& plane_name) const;

  ControllerActionResult ExecuteDeletePlaneAction(
      const std::string& db_path,
      const std::string& plane_name) const;

  // Asks the skills runtime of a running plane to read the plane catalog
  // again, for example after a new current version of an attached skill.
  void SyncSkillsRuntime(const std::string& db_path,
                         const naim::DesiredState& desired_state) const;

 private:
  struct PlaneStateUpdate {
    naim::DesiredState state;
    nlohmann::json state_v2;
  };

  // Throws PlaneRequestRefused.
  static PlaneStateUpdate ReadPlaneState(
      const std::string& desired_state_json,
      const std::optional<std::string>& expected_plane_name,
      const std::string& source_label);
  static PlaneStateUpdate ParsePlaneState(
      const std::string& desired_state_json,
      const std::optional<std::string>& expected_plane_name,
      const std::string& source_label);
  // Checks the member planes that a save of the plane would change. Each member
  // is checked alone: the check does not add the GPUs of the other planes.
  void CheckModelMembers(const std::string& db_path, const nlohmann::json& parent_v2,
                         const std::string& artifacts_root) const;
  static std::vector<naim::DesiredState> ModelMembers(const nlohmann::json& parent_v2);
  static bool IsStored(const std::string& db_path, const naim::DesiredState& desired_state);

  // Stages the member plane of each `models` entry of a multi-model plane and
  // deletes the member planes of removed entries. The lifecycle actions start,
  // stop and delete the members with their plane.
  int ApplyModelMembers(std::ostream& out,
                        const std::string& db_path,
                        const nlohmann::json& parent_v2,
                        const std::string& artifacts_root,
                        const std::string& source_label) const;

  Deps deps_;
  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller
