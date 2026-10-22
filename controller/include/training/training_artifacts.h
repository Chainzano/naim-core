#pragma once

#include "naim/state/sqlite_store.h"
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <sqlite3.h>

namespace naim::controller {

// Storage resolution changes a replica, not the graph edge that selected it.
inline nlohmann::json
WithTrainingWorkflowOrigin(nlohmann::json selected,
                           const nlohmann::json &binding) {
  for (const auto *key : {"workflow_run_id", "workflow_stage_id",
                          "workflow_output_key", "workflow_result_id"})
    if (binding.contains(key))
      selected[key] = binding.at(key);
    else
      selected.erase(key);
  return selected;
}

// Versions retain content identity. Replicas retain checked physical locations.
// Registration reads completed worker receipts, never browser-supplied paths.
class TrainingArtifacts {
public:
  explicit TrainingArtifacts(ControllerStore &store);
  void RegisterJob(const std::string &job_id, const std::string &name);
  nlohmann::json List();
  nlohmann::json Resolve(const std::string &sha256, const std::string &node,
                         bool require_local);
  void CommitJob(naim::ModelTrainingJobRecord &job);

  bool CanRetireWorkspace(const std::string &job_id);

  // Retire completed work or verified time-limited work. Call under the
  // workflow execution lease, before issuing the worker's contained deletion
  // request.
  nlohmann::json RetireWorkspace(const std::string &job_id,
                                 const std::string &execution_lease);
  void ConfirmWorkspaceRelease(const std::string &job_id,
                               const nlohmann::json &receipt,
                               int assignment_id);

private:
  friend class TrainingControllerChecks;
  void RegisterControllerInputs(int assignment_id);
  nlohmann::json CanonicalReplica(const std::string &sha256,
                                  const nlohmann::json &copy);
  nlohmann::json Version(const std::string &sha256);
  nlohmann::json ResolveTree(const std::string &sha256, const std::string &node,
                             bool require_local,
                             std::set<std::string> &ancestors,
                             std::size_t &count);
  ControllerStore &store_;
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
};

} // namespace naim::controller
