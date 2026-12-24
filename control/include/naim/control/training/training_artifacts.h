#pragma once

#include "naim/state/sqlite_store.h"
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <sqlite3.h>
#include <stdexcept>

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

inline nlohmann::json
WithTrainingModelReportOrigin(nlohmann::json report,
                              const nlohmann::json &model) {
  if (model.value("kind", std::string{}) == "report") {
    const auto origin = model.value("model_source", nlohmann::json::object());
    if (model.value("candidate_id", nlohmann::json()) !=
            report.at("candidate_id") ||
        model.value("dataset_manifest_sha256", nlohmann::json()) !=
            report.value("dataset_manifest_sha256", nlohmann::json()) ||
        model.value("split", nlohmann::json()) !=
            report.value("split", nlohmann::json()) ||
        !origin.is_object() ||
        origin.value("source_result_id", nlohmann::json()) !=
            report.at("candidate_id") ||
        !origin.value("source_stage_id", nlohmann::json()).is_string() ||
        origin.at("source_stage_id").get<std::string>().empty())
      throw std::invalid_argument(
          "The comparison does not identify its checked candidate model.");
    report["model_source"] = origin;
    return report;
  }
  if (model.value("kind", std::string{}) != "model" ||
      report.at("candidate_id") != model.at("workflow_result_id"))
    throw std::invalid_argument(
        "The report does not identify its connected model.");
  report["model_source"] = {
      {"source_stage_id", model.at("workflow_stage_id")},
      {"source_result_id", model.at("workflow_result_id")},
      {"source_handle", model.at("workflow_output_key")}};
  return report;
}

// Versions retain content identity. Replicas retain checked physical locations.
// Registration reads completed worker receipts, never browser-supplied paths.
class TrainingArtifacts {
public:
  explicit TrainingArtifacts(ControllerStore &store);
  void RegisterJob(const std::string &job_id, const std::string &name);
  nlohmann::json List();
  nlohmann::json ReadyReplicas(const std::string &sha256);
  std::vector<int> DatasetReceiptAssignments(const std::string &storage_node,
                                             const nlohmann::json &references);
  nlohmann::json Resolve(const std::string &sha256, const std::string &node,
                         bool require_local);
  void CommitJob(naim::ModelTrainingJobRecord &job);

  bool CanRetireWorkspace(const std::string &job_id);
  std::string WorkspaceReleaseState(const std::string &job_id);
  // Returns the state, time and last worker result of a recorded release.
  nlohmann::json WorkspaceReleaseStatus(const std::string &job_id);
  // Returns recorded releases with no active worker assignment.
  nlohmann::json StuckWorkspaceReleases();
  // Returns manual_stop or not_started for work that needs an operator choice.
  // Automatic cleanup and graph releases do not use this result.
  std::string OperatorReleaseKind(const std::string &job_id);
  // Explains why CanRetireWorkspace keeps this work.
  std::string WorkspaceRetentionReason(const std::string &job_id);
  nlohmann::json
  PreviewWorkspaceRelease(const std::string &job_id,
                          const nlohmann::json &operator_release = nullptr);

  // Retire completed work or verified time-limited work. Call under the
  // workflow execution lease, before issuing the worker's contained deletion
  // request.
  nlohmann::json
  RetireWorkspace(const std::string &job_id, const std::string &execution_lease,
                  const nlohmann::json &operator_release = nullptr);
  void ConfirmWorkspaceRelease(const std::string &job_id,
                               const nlohmann::json &receipt,
                               int assignment_id);

private:
  friend class TrainingControllerChecks;
  nlohmann::json BuildWorkspaceRelease(const std::string &job_id,
                                       const std::string &execution_lease,
                                       bool preview,
                                       const nlohmann::json &operator_release);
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
