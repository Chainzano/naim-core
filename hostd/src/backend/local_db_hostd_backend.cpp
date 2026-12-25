#include "naim/host/backend/local_db_hostd_backend.h"
#include "naim/host/app/hostd_lora_profile.h"
#include "naim/host/app/hostd_training_group_support.h"

#include "naim/runtime/training_publication_control.h"
#include <stdexcept>

namespace naim::hostd {

LocalDbHostdBackend::LocalDbHostdBackend(std::string db_path) : store_(std::move(db_path)) {
  store_.Initialize();
}

std::optional<naim::HostAssignment>
LocalDbHostdBackend::ClaimNextHostAssignment(const std::string &node_name,
                                             bool control_only,
                                             bool workspace_release_allowed,
                                             bool download_allowed) {
  const std::lock_guard lock(mutex_);
  return store_.ClaimNextHostAssignment(node_name, control_only,
                                        workspace_release_allowed, {},
                                        download_allowed);
}

std::optional<naim::HostAssignment>
LocalDbHostdBackend::ClaimRuntimeRequest(const std::string &node_name,
                                         const std::string &busy_plane) {
  const std::lock_guard lock(mutex_);
  return store_.ClaimNextHostAssignment(node_name, true, false, busy_plane);
}

bool LocalDbHostdBackend::TransitionClaimedHostAssignment(
    const int assignment_id,
    const naim::HostAssignmentStatus status,
    const std::string& status_message) {
  const std::lock_guard lock(mutex_);
  return store_.TransitionClaimedHostAssignment(assignment_id, status, status_message);
}

bool LocalDbHostdBackend::UpdateHostAssignmentProgress(
    const int assignment_id,
    const nlohmann::json& progress) {
  const std::lock_guard lock(mutex_);
  if (progress.value("lease_only", false)) return store_.RenewHostAssignmentLease(assignment_id);
  return store_.UpdateHostAssignmentProgress(assignment_id, progress.dump());
}

bool LocalDbHostdBackend::MayContinueTrainingPublication(
    int assignment_id, bool saving_completed_work) {
  const std::lock_guard lock(mutex_);
  const auto assignment = store_.LoadHostAssignment(assignment_id);
  if (!assignment || assignment->assignment_type != "model-training-run" ||
      assignment->status != naim::HostAssignmentStatus::Claimed)
    return false;
  const auto payload = nlohmann::json::parse(assignment->desired_state_json);
  auto job = store_.LoadModelTrainingJob(payload.at("job_id"));
  const auto group = payload.value("lora_group", nlohmann::json::object());
  if (job && group.value("rank", 0) == 1 &&
      group.at("primary_node") == job->node_name &&
      group.at("peer_node") == assignment->node_name &&
      nlohmann::json::parse(job->training_config_json).at("lora_peer_node") ==
          assignment->node_name)
    job->node_name = assignment->node_name;
  if (job && payload.contains("training_group")) {
    const auto &group = payload.at("training_group");
    const auto &workers = group.at("workers");
    const auto index = group.at("node_index").get<std::size_t>();
    const auto config = nlohmann::json::parse(job->training_config_json);
    const auto placement = config.value("training_placement", nlohmann::json::object());
    if (!workers.is_array() || index >= workers.size() ||
        workers.at(index).at("node_name") != assignment->node_name ||
        workers.front().at("node_name") != job->node_name ||
        placement.value("workers", nlohmann::json::array()) != workers ||
        placement.value("mode", std::string{}) != group.at("mode").get<std::string>())
      return false;
    job->node_name = assignment->node_name;
  }
  return job &&
         naim::MaySaveTrainingResults(*assignment, *job,
                                      saving_completed_work) &&
         store_.RenewHostAssignmentLease(assignment_id);
}

bool LocalDbHostdBackend::IsTrainingAssignmentClosed(int assignment_id) {
  const std::lock_guard lock(mutex_);
  const auto assignment = store_.LoadHostAssignment(assignment_id);
  return assignment && naim::TrainingAssignmentClosed(*assignment);
}

bool LocalDbHostdBackend::MayContinueModelDownload(int assignment_id) {
  const std::lock_guard lock(mutex_);
  const auto assignment = store_.LoadHostAssignment(assignment_id);
  if (!assignment || assignment->assignment_type != "model-library-download" ||
      assignment->status != naim::HostAssignmentStatus::Claimed)
    return false;
  const auto payload =
      nlohmann::json::parse(assignment->desired_state_json, nullptr, false);
  const auto job = store_.LoadModelLibraryDownloadJob(
      payload.is_object() ? payload.value("job_id", std::string{}) : std::string{});
  return job && job->status != "stopping" && job->status != "stopped";
}

nlohmann::json LocalDbHostdBackend::RequestModelArtifactChunk(
    const std::string&,
    const std::string&,
    const std::string&,
    std::uintmax_t,
    std::uintmax_t, int) {
  throw std::runtime_error("model artifact chunk relay requires a controller backend");
}

nlohmann::json LocalDbHostdBackend::LoadModelArtifactChunk(
    const std::string&,
    int) {
  throw std::runtime_error("model artifact chunk relay requires a controller backend");
}

nlohmann::json LocalDbHostdBackend::RequestModelArtifactManifest(
    const std::string&,
    const std::string&,
    const std::vector<std::string>&, int) {
  throw std::runtime_error("model artifact manifest relay requires a controller backend");
}

nlohmann::json LocalDbHostdBackend::LoadModelArtifactManifest(
    const std::string&,
    int) {
  throw std::runtime_error("model artifact manifest relay requires a controller backend");
}

nlohmann::json LocalDbHostdBackend::RequestFileTransferTicket(
    const std::string&,
    const std::string&,
    const std::vector<std::string>&, int) {
  return nlohmann::json{{"status", "not_available"}};
}

nlohmann::json LocalDbHostdBackend::ValidateFileTransferTicket(
    const std::string&,
    const std::string&) {
  return nlohmann::json{{"status", "denied"}};
}

nlohmann::json LocalDbHostdBackend::RequestFileUploadTicket(
    const std::string&,
    const std::string&,
    const std::string&,
    const std::string&,
    std::uintmax_t,
    bool, int) {
  return nlohmann::json{{"status", "not_available"}};
}

nlohmann::json LocalDbHostdBackend::ValidateFileUploadTicket(
    const std::string&,
    const std::string&) {
  return nlohmann::json{{"status", "denied"}};
}

void LocalDbHostdBackend::UpsertHostObservation(const naim::HostObservation& observation) {
  const std::lock_guard lock(mutex_);
  store_.UpsertHostObservation(observation);
  if (auto host = store_.LoadRegisteredHost(observation.node_name)) {
    auto capabilities = nlohmann::json::parse(host->capabilities_json);
    capabilities["runtime_capabilities"]["training_lora_pair"] = LoraPairEnabled() ? 1 : 0;
    capabilities["runtime_capabilities"]["training_groups"] = TrainingGroupsEnabled() ? 1 : 0;
    capabilities["runtime_capabilities"]["training_groups_tls"] = TrainingGroupsTlsEnabled() ? 1 : 0;
    capabilities["runtime_capabilities"]["training_executor"] = 1;
    capabilities["runtime_capabilities"]["training_credentials"] = 1;
    capabilities["runtime_capabilities"]["training_storage_browser"] = 1;
    capabilities["runtime_capabilities"]["reader_checkpoint_comparison"] = 1;
    host->capabilities_json = capabilities.dump();
    store_.UpsertRegisteredHost(*host);
  }
}

void LocalDbHostdBackend::UpsertHostTelemetry(const naim::HostTelemetryFrame&) {
  const std::lock_guard lock(mutex_);
  // Local DB mode has no long-lived controller process to receive live telemetry.
}

void LocalDbHostdBackend::AppendEvent(const naim::EventRecord& event) {
  const std::lock_guard lock(mutex_);
  store_.AppendEvent(event);
}

void LocalDbHostdBackend::UpsertDiskRuntimeState(const naim::DiskRuntimeState& state) {
  const std::lock_guard lock(mutex_);
  store_.UpsertDiskRuntimeState(state);
}

std::optional<naim::DiskRuntimeState> LocalDbHostdBackend::LoadDiskRuntimeState(
    const std::string& disk_name,
    const std::string& node_name) {
  const std::lock_guard lock(mutex_);
  return store_.LoadDiskRuntimeState(disk_name, node_name);
}

}  // namespace naim::hostd
