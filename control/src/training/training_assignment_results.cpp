#include "naim/control/training/training_assignment_results.h"

#include <stdexcept>

#include "naim/control/host/host_assignment_job.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_lora_pair.h"
#include "naim/control/training/training_placement.h"
#include "naim/control/training/training_progress_store.h"

namespace naim::controller {

using nlohmann::json;

TrainingAssignmentResults::TrainingAssignmentResults(naim::ControllerStore& store)
    : store_(store) {}

void TrainingAssignmentResults::RecordProgress(const naim::HostAssignment& assignment,
                                               const json& progress) const {
  auto job = CurrentJob(assignment);
  if (!job.has_value()) {
    return;
  }
  const auto phase = progress.value("phase", std::string{});
  const auto config = json::parse(job->training_config_json);
  const bool paired = ReadTrainingPlacement(config).has_value() || !LoraPeer(config).empty();
  const bool ended = phase == "stopped" || phase == "failed";
  if (job->status != "stopping" || (ended && !paired)) {
    job->status = phase == "stopped" && !paired ? "stopped" : "running";
    job->phase = progress.value("phase", std::string("running"));
    job->error_message.clear();
    job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    store_.UpsertModelTrainingJob(*job);
  }
  AppendEvents(*job, progress.value("event_kind", std::string("event")), progress);
}

void TrainingAssignmentResults::Complete(const naim::HostAssignment& assignment,
                                         const std::string& message) const {
  Finish(assignment, "completed", message.empty() ? "training job completed" : message);
}

void TrainingAssignmentResults::Fail(const naim::HostAssignment& assignment,
                                     const std::string& message) const {
  Finish(assignment, "failed", message.empty() ? "training job failed" : message);
}

void TrainingAssignmentResults::Finish(const naim::HostAssignment& assignment,
                                       const std::string& status,
                                       const std::string& message) const {
  const auto payload = json::parse(assignment.desired_state_json);
  if (payload.contains("training_group")) {
    if (auto job = store_.LoadModelTrainingJob(HostAssignmentJob::Id(assignment));
        job && ReconcileTrainingGroup(store_, *job))
      return;
  }
  if (payload.contains("lora_group")) {
    if (auto pair = store_.LoadModelTrainingJob(HostAssignmentJob::Id(assignment));
        pair && ReconcileLoraTrainingJob(store_, *pair))
      return;
  }
  auto job = CurrentJob(assignment);
  if (!job.has_value()) {
    return;
  }
  job->status = job->status == "stopped" ? "stopped" : status;
  job->phase = job->status;
  job->error_message = status == "failed" ? message : "";
  job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store_.UpsertModelTrainingJob(*job);
  AppendEvents(*job, "event", json{{"phase", status}, {"status", status}, {"message", message}});
}

std::optional<naim::ModelTrainingJobRecord> TrainingAssignmentResults::CurrentJob(
    const naim::HostAssignment& assignment) const {
  const auto payload = json::parse(assignment.desired_state_json);
  if (LoraPeerAssignment(payload) ||
      payload.value("training_group", json::object()).value("node_index", 0) != 0)
    return std::nullopt;
  const auto job_id = HostAssignmentJob::Id(assignment);
  if (job_id.empty()) {
    return std::nullopt;
  }
  auto job = store_.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return std::nullopt;
  }
  for (const auto& other :
       store_.LoadHostAssignments(job->node_name, std::nullopt, "training:" + job_id)) {
    if (other.assignment_type == "model-training-run" && other.id > assignment.id) {
      return std::nullopt;
    }
  }
  return job;
}

void TrainingAssignmentResults::AppendEvents(const naim::ModelTrainingJobRecord& job,
                                             const std::string& kind, const json& payload) {
  if (job.progress_store_path.empty()) {
    return;
  }
  TrainingProgressStore store(job.progress_store_path);
  store.Open();
  if (!payload.contains("batch")) {
    store.Append(kind, payload);
    return;
  }
  const auto& batch = payload.at("batch");
  if (!batch.is_array() || batch.size() > 200) {
    throw std::runtime_error("invalid training progress batch");
  }
  for (const auto& event : batch) {
    const auto event_kind = event.value("event_kind", std::string{});
    if (event_kind != "metric" && event_kind != "log" && event_kind != "event") {
      throw std::runtime_error("invalid training progress kind");
    }
    store.Append(event_kind, event);
  }
}

}  // namespace naim::controller
