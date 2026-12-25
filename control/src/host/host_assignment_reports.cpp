#include "naim/control/host/host_assignment_reports.h"

#include <algorithm>
#include <map>
#include <optional>
#include <utility>

#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/control/model/model_download_assignment.h"
#include "naim/control/model/model_library_service.h"
#include "naim/control/training/training_assignment_results.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_lora_pair.h"
#include "naim/control/training/training_placement.h"
#include "naim/control/training/training_controller_checks.h"
#include "naim/runtime/training_publication_control.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr auto kTrainingRun = "model-training-run";
constexpr auto kModelDownload = "model-library-download";
constexpr auto kModelDelete = "model-library-delete";
constexpr auto kApplyNodeState = "apply-node-state";

}  // namespace

HostAssignmentReports::HostAssignmentReports(std::string db_path, naim::ControllerStore& store,
                                             const ControlSettings& settings)
    : db_path_(std::move(db_path)), store_(store), settings_(settings) {}

json HostAssignmentReports::Progress(const naim::HostAssignment& assignment,
                                     const json& report) const {
  if (report.value("control_poll", false)) {
    return json{{"continue", MayContinue(assignment, report)},
                {"closed", naim::TrainingAssignmentClosed(assignment)},
                {"assignment_id", assignment.id}};
  }
  const auto answer = [&](bool updated) {
    return json{
        {"service", "naim-controller"}, {"updated", updated}, {"assignment_id", assignment.id}};
  };
  if (assignment.assignment_type == kTrainingRun &&
      assignment.status == naim::HostAssignmentStatus::Claimed) {
    RenewGpuLease(assignment);
  }
  if (assignment.assignment_type == kModelDelete) {
    ModelLibraryService::ApplyRemoteDeleteProgress(store_, assignment, report);
  }
  if (report.value("lease_only", false)) {
    return answer(store_.RenewHostAssignmentLease(assignment.id));
  }
  if (IsAppliedTraining(assignment)) {
    return answer(true);
  }
  const bool updated = store_.UpdateHostAssignmentProgress(assignment.id, report.dump());
  if (updated && assignment.assignment_type == kModelDownload) {
    ModelDownloadAssignment(store_).RecordProgress(assignment, report);
  }
  if (updated && assignment.assignment_type == kTrainingRun) {
    TrainingAssignmentResults(store_).RecordProgress(assignment, report);
  }
  return answer(updated);
}

json HostAssignmentReports::Applied(const naim::HostAssignment& assignment,
                                    const std::string& message) const {
  const bool updated =
      IsAppliedTraining(assignment) ||
      store_.TransitionClaimedHostAssignment(assignment.id, naim::HostAssignmentStatus::Applied,
                                             message);
  if (updated && assignment.assignment_type == kModelDownload) {
    ModelDownloadAssignment(store_).Complete(assignment);
  }
  // The files are gone also when the result comes after the lease expired.
  if (assignment.assignment_type == kModelDelete) {
    ModelLibraryService::ApplyRemoteDeleteResult(store_, assignment, true, message);
  }
  if (updated && assignment.assignment_type == kTrainingRun) {
    TrainingAssignmentResults(store_).Complete(assignment, message);
  }
  if (updated) {
    KnowledgeVaultService(settings_).RecordApplyResult(
        db_path_, assignment, naim::HostAssignmentStatus::Applied, message);
  }
  if (updated && assignment.assignment_type == kApplyNodeState) {
    RecordAppliedGeneration(assignment);
  }
  return json{
      {"service", "naim-controller"}, {"updated", updated}, {"assignment_id", assignment.id}};
}

json HostAssignmentReports::Failed(const naim::HostAssignment& assignment,
                                   const std::string& message, bool retry) const {
  const bool updated = store_.TransitionClaimedHostAssignment(
      assignment.id,
      retry ? naim::HostAssignmentStatus::Pending : naim::HostAssignmentStatus::Failed, message);
  if (updated && !retry) {
    if (assignment.assignment_type == kModelDownload) {
      ModelDownloadAssignment(store_).Fail(assignment, message);
    }
    if (assignment.assignment_type == kModelDelete) {
      ModelLibraryService::ApplyRemoteDeleteResult(store_, assignment, false, message);
    }
    if (assignment.assignment_type == kTrainingRun) {
      TrainingAssignmentResults(store_).Fail(assignment, message);
    }
    KnowledgeVaultService(settings_).RecordApplyResult(db_path_, assignment,
                                                       naim::HostAssignmentStatus::Failed, message);
  }
  return json{{"service", "naim-controller"},
              {"updated", updated},
              {"assignment_id", assignment.id},
              {"retry", retry}};
}

bool HostAssignmentReports::MayContinue(const naim::HostAssignment& assignment,
                                        const json& report) const {
  if (assignment.status != naim::HostAssignmentStatus::Claimed) {
    return false;
  }
  if (assignment.assignment_type == kTrainingRun) {
    const auto payload = json::parse(assignment.desired_state_json);
    const auto job = store_.LoadModelTrainingJob(payload.at("job_id"));
    if (!job)
      return false;
    if (payload.contains("training_group")) {
      const auto placement =
          ReadTrainingPlacement(json::parse(job->training_config_json));
      if (!placement)
        return false;
      const auto &group = payload.at("training_group");
      const auto index = group.at("node_index").get<std::size_t>();
      if (index >= placement->workers.size() ||
          placement->workers.at(index).node_name != assignment.node_name)
        return false;
      const auto latest = LatestTrainingAssignment(store_, assignment.node_name, job->id);
      if (!latest || latest->id != assignment.id)
        return false;
      // Finalization still records usage and reports the exit of a failed or stopped rank.
      if (report.value("saving_completed_work", false))
        return store_.RenewHostAssignmentLease(assignment.id);
      if (job->status != "queued" && job->status != "running")
        return false;
      if (placement->mode == "joint")
        for (const auto &worker : placement->workers) {
          const auto member = LatestTrainingAssignment(store_, worker.node_name, job->id);
          if (!member || member->desired_generation != assignment.desired_generation ||
              member->status == HostAssignmentStatus::Failed ||
              member->status == HostAssignmentStatus::Superseded)
            return false;
        }
      return store_.RenewHostAssignmentLease(assignment.id);
    }
    const auto group = payload.value("lora_group", json::object());
    if (!group.empty()) {
      const auto rank = group.at("rank").get<int>();
      const auto other_node =
          group.at(rank == 0 ? "peer_node" : "primary_node").get<std::string>();
      const auto other = LatestTrainingAssignment(store_, other_node, job->id);
      const auto config = json::parse(job->training_config_json);
      const auto expected_node = rank == 0 ? job->node_name : LoraPeer(config);
      if (assignment.node_name != expected_node || !other ||
          other->desired_generation != assignment.desired_generation)
        return false;
      // A stopped or failed rank still has to settle its lease and report
      // its exit. Hostd checks its terminal receipt before publication.
      if (report.value("saving_completed_work", false))
        return store_.RenewHostAssignmentLease(assignment.id);
      if (other->status == HostAssignmentStatus::Failed ||
          other->status == HostAssignmentStatus::Superseded)
        return false;
      if (rank == 1)
        return (job->status == "queued" || job->status == "running") &&
               store_.RenewHostAssignmentLease(assignment.id);
    }
    return naim::MaySaveTrainingResults(
               assignment, *job, report.value("saving_completed_work", false)) &&
           store_.RenewHostAssignmentLease(assignment.id);
  }
  return assignment.assignment_type == kModelDownload &&
         ModelDownloadAssignment(store_).MayContinue(assignment);
}

void HostAssignmentReports::RenewGpuLease(const naim::HostAssignment& assignment) const {
  const auto payload = json::parse(assignment.desired_state_json);
  const auto config = payload.value("training_config", json::object());
  if (!config.contains("gpu_lease_id")) {
    return;
  }
  if (config.contains("controller_budget_source")) {
    TrainingControllerChecks(db_path_, "")
        .WorkerBudget(assignment.node_name, assignment.id,
                      {{"action", "renew_queued"},
                       {"assignment_id", assignment.id},
                       {"lease_id", config.at("gpu_lease_id")}});
    return;
  }
  TrainingBudgetLedger(db_path_).RenewQueued(config.at("gpu_lease_id"), assignment.id,
                                             assignment.node_name, payload.at("job_id"));
}

void HostAssignmentReports::RecordAppliedGeneration(const naim::HostAssignment& assignment) const {
  std::map<std::string, naim::HostAssignment> latest;
  for (const auto& candidate :
       store_.LoadHostAssignments(std::nullopt, std::nullopt, assignment.plane_name)) {
    const auto found = latest.find(candidate.node_name);
    if (found == latest.end() || found->second.id < candidate.id) {
      latest[candidate.node_name] = candidate;
    }
  }
  const bool converged = std::all_of(latest.begin(), latest.end(), [&](const auto& entry) {
    const auto& candidate = entry.second;
    return candidate.assignment_type != kApplyNodeState ||
           candidate.desired_generation != assignment.desired_generation ||
           candidate.status == naim::HostAssignmentStatus::Applied ||
           candidate.status == naim::HostAssignmentStatus::Superseded;
  });
  if (converged) {
    store_.UpdatePlaneAppliedGeneration(assignment.plane_name, assignment.desired_generation);
  }
}

bool HostAssignmentReports::IsAppliedTraining(const naim::HostAssignment& assignment) {
  return assignment.status == naim::HostAssignmentStatus::Applied &&
         (assignment.assignment_type == kTrainingRun ||
          assignment.assignment_type == "model-training-inspect");
}

}  // namespace naim::controller
