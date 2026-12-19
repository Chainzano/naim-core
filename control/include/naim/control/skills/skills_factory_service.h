#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/plane/plane_mutation_service.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/control/skills/plane_skill_runner_client.h"
#include "naim/control/skills/skill_runner_client.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

inline constexpr const char* kSkillsFactoryApiRoot = "/api/v1/skills-factory";

// The first problem of the parent chain of a program version: a version that
// is not approved, or a deleted or blocked skill. Empty when the chain can run.
// Throws std::invalid_argument for a broken chain (cycle, missing version).
std::string SkillChainProblem(naim::ControllerStore& store,
                              const naim::SkillVersionRecord& version);

// The versions from the root skill to `version`. Throws
// std::invalid_argument for a broken chain.
std::vector<naim::SkillVersionRecord> SkillRunnerVersions(
    naim::ControllerStore& store, const naim::SkillVersionRecord& version);

// One runner chain item without its files: skillId, version, entrypoint,
// effects and ctxGroups.
nlohmann::json SkillRunnerPackage(const naim::SkillVersionRecord& version);

// The runner chain of a program version: the versions from the root skill to
// `version`, each with its package files.
nlohmann::json BuildSkillRunnerChain(naim::ControllerStore& store,
                                     const naim::SkillVersionRecord& version);

// The canonical skill catalog: skills, immutable versions, packages, review,
// revocation and the move of child skills to other parent versions.
class SkillsFactoryService final {
 public:
  using ResolveArtifactsRootFn = std::function<std::string(
      const std::string& db_path,
      const std::string& plane_name,
      const std::string& fallback_artifacts_root)>;
  // The review runner of a plane (PlaneSkillRunnerCall).
  using PlaneSkillRunnerFn = std::function<SkillRunnerCall(const std::string& db_path,
                                                           const std::string& plane)>;

  // A conflict with other skills, for example a deletion of a skill that
  // another skill extends. The HTTP API answers 409.
  class Conflict final : public std::runtime_error {
   public:
    using std::runtime_error::runtime_error;
  };

  // A skill, version, package or group does not exist. The HTTP API
  // answers 404; other runtime errors are internal faults (500).
  class NotFound final : public std::runtime_error {
   public:
    using std::runtime_error::runtime_error;
  };

  SkillsFactoryService(
      PlaneMutationService plane_mutation_service,
      ResolveArtifactsRootFn resolve_artifacts_root,
      const ControllerNodeNames& nodes,
      SkillRunnerCall skill_runner,
      PlaneSkillRunnerFn plane_skill_runner);

  nlohmann::json BuildListPayload(const std::string& db_path) const;
  nlohmann::json BuildSkillPayload(const std::string& db_path,
                                   const std::string& skill_id) const;
  nlohmann::json CreateSkill(const std::string& db_path,
                             const nlohmann::json& payload) const;
  nlohmann::json UpdateSkill(const std::string& db_path,
                             const std::string& skill_id,
                             const nlohmann::json& payload) const;
  nlohmann::json DeleteSkill(const std::string& db_path,
                             const std::string& skill_id,
                             const std::string& fallback_artifacts_root) const;

  nlohmann::json CreateVersion(const std::string& db_path,
                               const std::string& skill_id,
                               const nlohmann::json& payload) const;
  nlohmann::json BuildVersionPayload(const std::string& db_path,
                                     const std::string& skill_id,
                                     int version) const;
  nlohmann::json BuildPackagePayload(const std::string& db_path,
                                     const std::string& skill_id,
                                     int version) const;
  // Checks and tests a draft version. Passed: the version becomes the
  // current version and the child skills move to it. Failed: rejected.
  // With "plane" in `payload` the skill runner of that plane reviews the
  // version; without it the runner of the controller process does.
  nlohmann::json ApproveVersion(const std::string& db_path,
                                const std::string& skill_id,
                                int version,
                                const nlohmann::json& payload = nlohmann::json::object()) const;
  // Revokes an approved version. The skill goes back to its last other
  // approved version, and its child skills follow.
  nlohmann::json RevokeVersion(const std::string& db_path,
                               const std::string& skill_id,
                               int version,
                               const nlohmann::json& payload) const;

  nlohmann::json CreateGroup(const std::string& db_path,
                             const nlohmann::json& payload) const;
  nlohmann::json RenameGroup(const std::string& db_path,
                             const nlohmann::json& payload) const;
  nlohmann::json DeleteGroup(const std::string& db_path,
                             const nlohmann::json& payload) const;

 private:
  struct GroupMutationInput {
    std::string path;
  };

  static GroupMutationInput ParseGroupMutationInput(const nlohmann::json& payload,
                                                    const char* key);
  static std::string GenerateSkillId();

  nlohmann::json BuildSkillSummary(naim::ControllerStore& store,
                                   const naim::SkillsFactorySkillRecord& skill,
                                   const std::vector<naim::DesiredState>& desired_states) const;
  // Reviews a draft version with `runner` and saves the result. Returns the
  // saved version. `revoked` is set inside the cascade of a revocation: then
  // the children of this skill are blocked when they cannot move.
  naim::SkillVersionRecord Review(naim::ControllerStore& store,
                                  naim::SkillVersionRecord version,
                                  const SkillRunnerCall& runner,
                                  bool revoked = false) const;
  // Moves the skills whose current version extends {parent_id, from_version},
  // and the blocked skills whose parent version of `parent_id` is no longer
  // approved, to the parent version `to_version` (0: none). `runner`
  // reviews the moved versions. `revoked` blocks them when the move fails.
  void MoveChildren(naim::ControllerStore& store, const std::string& parent_id,
                    int from_version, int to_version, const SkillRunnerCall& runner,
                    bool revoked) const;
  // Sends /v1/sync to the skills runtime of each running plane with skills.
  void SyncPlanes(naim::ControllerStore& store) const;

  PlaneMutationService plane_mutation_service_;
  const ControllerNodeNames& nodes_;
  ResolveArtifactsRootFn resolve_artifacts_root_;
  SkillRunnerCall skill_runner_;
  PlaneSkillRunnerFn plane_skill_runner_;
};

}  // namespace naim::controller
