#pragma once

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/plane/plane_mutation_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The skills of one plane: Skills Factory skills that are attached to the
// plane, and the binding of each skill (enabled, sessions, links). The
// content of the skills is changed only in the Skills Factory.
class PlaneSkillCatalogService final {
public:
  // The plane, the skill or the package does not exist, or the skill is not
  // attached to the plane. The plane routes answer 404.
  class NotFound final : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
  };

  using ResolveArtifactsRootFn = std::function<std::string(
      const std::string &db_path, const std::string &plane_name,
      const std::string &fallback_artifacts_root)>;

  PlaneSkillCatalogService(PlaneMutationService plane_mutation_service,
                           ResolveArtifactsRootFn resolve_artifacts_root);

  // {"skills":[item]}. An item has the skill fields, the binding fields,
  // `current` (the current version JSON or null) and `chain` (the versions
  // that the current version extends, from the parent to the root).
  nlohmann::json BuildListPayload(const std::string &db_path,
                                  const std::string &plane_name) const;
  nlohmann::json BuildSkillPayload(const std::string &db_path,
                                   const std::string &plane_name,
                                   const std::string &skill_id) const;
  // A new binding allows `allowed_effects`, by default only read. An attached
  // skill keeps its binding.
  nlohmann::json AttachSkill(
      const std::string &db_path, const std::string &plane_name,
      const std::string &skill_id, const std::string &fallback_artifacts_root,
      const std::optional<std::vector<std::string>> &allowed_effects = std::nullopt) const;
  // Changes the binding: {"enabled"?, "session_ids"?, "naim_links"?,
  // "allowed_effects"?}. allowed_effects is a subset of read, write, network
  // and device: the effects that programs of this skill may use in the plane.
  nlohmann::json UpdateBinding(const std::string &db_path,
                               const std::string &plane_name,
                               const std::string &skill_id,
                               const nlohmann::json &payload,
                               const std::string &fallback_artifacts_root) const;
  nlohmann::json DetachSkill(const std::string &db_path,
                             const std::string &plane_name,
                             const std::string &skill_id,
                             const std::string &fallback_artifacts_root) const;
  // The package blob bytes. Only a package of the current version of a
  // skill attached to the plane, or of a version in its chain, is returned.
  std::string LoadPackageBlob(const std::string &db_path,
                              const std::string &plane_name,
                              const std::string &sha256) const;

private:
  void PersistDesiredState(const std::string &db_path,
                           const naim::DesiredState &desired_state,
                           const std::string &fallback_artifacts_root,
                           const std::string &source_label) const;

  PlaneMutationService plane_mutation_service_;
  ResolveArtifactsRootFn resolve_artifacts_root_;
};

} // namespace naim::controller
