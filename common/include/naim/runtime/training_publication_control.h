#pragma once

#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim {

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
