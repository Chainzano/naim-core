#pragma once

#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim {

// A clean exit retained its exports. Verification and canonical publication
// still have to complete before these results can be used by another action.
inline nlohmann::json TrainingExportReceipt(const nlohmann::json &report,
                                            const std::string &job_id,
                                            int assignment_id, int exit_code) {
  if (!report.is_object() || exit_code != 0 ||
      report.value("job_id", nlohmann::json()) != job_id ||
      report.value("assignment_id", nlohmann::json()) != assignment_id ||
      report.value("status", nlohmann::json()) != "finalizing")
    return nullptr;
  return {{"job_id", job_id},
          {"assignment_id", assignment_id},
          {"status", "finalizing"},
          {"compute_status", report.value("stop_reason", std::string{}).empty()
                                 ? "completed"
                                 : "stopped"}};
}

// A reclaimed publication must resume the same compute result.
inline bool HasTrainingPublicationProgress(const HostAssignment &assignment) {
  if (assignment.assignment_type != "model-training-run")
    return false;
  const auto progress =
      nlohmann::json::parse(assignment.progress_json, nullptr, false);
  const auto payload =
      nlohmann::json::parse(assignment.desired_state_json, nullptr, false);
  if (!progress.is_object() || !payload.is_object() ||
      !payload.contains("job_id"))
    return false;
  const auto report = progress.value("report", nlohmann::json());
  if (!report.is_object() ||
      report.value("job_id", nlohmann::json()) != payload.at("job_id") ||
      report.value("assignment_id", nlohmann::json()) != assignment.id)
    return false;
  const auto publication =
      report.value("storage_publication", nlohmann::json());
  if (!publication.is_object())
    return false;
  const auto status = publication.value("status", nlohmann::json());
  return status == "publishing" || status == "verified" || status == "failed";
}

// A stop prevents input preparation. Finished work can still be saved.
inline bool MaySaveTrainingResults(const HostAssignment &assignment,
                                   const ModelTrainingJobRecord &job,
                                   bool saving_completed_work) {
  if (assignment.assignment_type != "model-training-run" ||
      assignment.status != HostAssignmentStatus::Claimed ||
      assignment.node_name != job.node_name || job.status == "failed" ||
      job.status == "cancelled")
    return false;
  if (job.status != "stopping" && job.status != "stopped")
    return true;
  if (!saving_completed_work)
    return false;
  const auto progress =
      nlohmann::json::parse(assignment.progress_json, nullptr, false);
  if (!progress.is_object() || !progress.contains("report") ||
      !progress.at("report").is_object())
    return false;
  const auto &report = progress.at("report");
  return report.value("job_id", nlohmann::json()) == job.id &&
         report.value("assignment_id", nlohmann::json()) == assignment.id &&
         (report.value("compute_status", nlohmann::json()) == "completed" ||
          report.value("compute_status", nlohmann::json()) == "stopped");
}

// A terminal assignment is closed only with the final receipt of its own
// attempt. A lost lease without this receipt keeps its container.
inline bool TrainingAssignmentClosed(const HostAssignment &assignment) {
  if (assignment.assignment_type != "model-training-run" ||
      (assignment.status != HostAssignmentStatus::Applied &&
       assignment.status != HostAssignmentStatus::Failed))
    return false;
  const auto payload =
      nlohmann::json::parse(assignment.desired_state_json, nullptr, false);
  const auto progress =
      nlohmann::json::parse(assignment.progress_json, nullptr, false);
  if (!payload.is_object() || !payload.contains("job_id") ||
      !progress.is_object() || !progress.contains("report") ||
      !progress.at("report").is_object())
    return false;
  const auto &report = progress.at("report");
  const auto status = report.value("status", nlohmann::json());
  return report.value("job_id", nlohmann::json()) == payload.at("job_id") &&
         report.value("assignment_id", nlohmann::json()) == assignment.id &&
         (status == "completed" || status == "stopped" || status == "failed");
}

} // namespace naim
