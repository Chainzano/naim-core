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

} // namespace naim
