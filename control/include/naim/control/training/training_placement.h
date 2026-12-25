#pragma once

#include <algorithm>
#include <charconv>
#include <iterator>
#include <string_view>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/control/training/training_lora_pair.h"
#include "naim/runtime/training_publication_control.h"

namespace naim::controller {

struct TrainingWorkerPlacement {
  std::string node_name;
  std::vector<std::string> gpu_ids;
};

struct TrainingPlacement {
  std::string mode;
  std::vector<TrainingWorkerPlacement> workers;
  int world_size = 0;
};

inline std::optional<TrainingPlacement> ReadTrainingPlacement(const nlohmann::json &config) {
  if (!config.contains("training_placement"))
    return std::nullopt;
  const auto &raw = config.at("training_placement");
  if (raw.is_object() && raw.empty())
    return std::nullopt;
  if (!raw.is_object() || raw.size() != 2 || !raw.contains("mode") ||
      !raw.at("mode").is_string() || !raw.contains("workers") ||
      !raw.at("workers").is_array() || raw.at("workers").empty() ||
      raw.at("workers").size() > 64)
    throw std::invalid_argument("Set a training placement mode and 1 to 64 workers.");
  if (!LoraPeer(config).empty())
    throw std::invalid_argument("Choose one training placement format.");
  TrainingPlacement placement;
  placement.mode = raw.at("mode").get<std::string>();
  if (placement.mode != "joint" && placement.mode != "independent")
    throw std::invalid_argument("Select joint or independent training.");
  const auto identifier = [](const nlohmann::json &value) {
    if (!value.is_string())
      return false;
    const auto &text = value.get_ref<const std::string &>();
    return !text.empty() && text.size() <= 128 &&
           std::none_of(text.begin(), text.end(),
                        [](unsigned char ch) { return ch <= 32 || ch == 127; });
  };
  std::set<std::string> nodes;
  for (const auto &raw_worker : raw.at("workers")) {
    if (!raw_worker.is_object() || raw_worker.size() != 2 ||
        !raw_worker.contains("node_name") || !identifier(raw_worker.at("node_name")) ||
        !raw_worker.contains("gpu_ids") || !raw_worker.at("gpu_ids").is_array() ||
        raw_worker.at("gpu_ids").empty() || raw_worker.at("gpu_ids").size() > 64)
      throw std::invalid_argument("Select a worker and 1 to 64 GPUs per worker.");
    TrainingWorkerPlacement worker;
    worker.node_name = raw_worker.at("node_name").get<std::string>();
    if (!nodes.insert(worker.node_name).second)
      throw std::invalid_argument("Select each training worker once.");
    std::set<std::string> devices;
    for (const auto &gpu : raw_worker.at("gpu_ids")) {
      if (!identifier(gpu) || !devices.insert(gpu.get<std::string>()).second)
        throw std::invalid_argument("Select distinct GPU identifiers on each worker.");
      worker.gpu_ids.push_back(gpu.get<std::string>());
    }
    placement.world_size += static_cast<int>(worker.gpu_ids.size());
    placement.workers.push_back(std::move(worker));
  }
  if (placement.world_size < 2 || placement.world_size > 1024)
    throw std::invalid_argument("Select 2 to 1024 GPUs for a training group.");
  return placement;
}

inline std::vector<std::pair<std::string, int>> GroupLeaseMembers(
    const TrainingPlacement &placement) {
  std::vector<std::pair<std::string, int>> members;
  for (const auto &worker : placement.workers)
    members.emplace_back(worker.node_name, static_cast<int>(worker.gpu_ids.size()));
  return members;
}

inline void SetGroupLeases(nlohmann::json &config, const nlohmann::json &budget,
                           const nlohmann::json &leases) {
  config["experiment_budget_id"] = budget;
  config["training_group_lease_ids"] = nlohmann::json::array();
  for (const auto &lease : leases)
    config["training_group_lease_ids"].push_back(lease.at("id"));
  config["gpu_lease_id"] = config.at("training_group_lease_ids").front();
}

inline nlohmann::json TrainingPlacementField() {
  return {{"key", "training_placement"}, {"type", "training_placement"},
          {"label", "Training group"}, {"default", nlohmann::json::object()},
          {"help", "Select the workers and GPUs. The first worker publishes the result. "
                   "Independent training keeps each worker's local results."}};
}

inline nlohmann::json TrainingWorkerCapabilities(ControllerStore &store,
                                                const std::string &node,
                                                bool needs_tls = false) {
  const auto host = store.LoadRegisteredHost(node);
  if (!host || host->registration_state != "registered" ||
      host->session_state != "connected")
    throw std::invalid_argument("Connect and register all training workers.");
  const auto caps = nlohmann::json::parse(host->capabilities_json);
  const auto runtime = caps.value("runtime_capabilities", nlohmann::json::object());
  if (runtime.value("training_groups", 0) != 1 || runtime.value("training_budget", 0) != 1)
    throw std::invalid_argument("Update every worker to support training groups and GPU leases.");
  if (needs_tls && runtime.value("training_groups_tls", 0) != 1)
    throw std::invalid_argument("Configure authenticated peer connections on every joint worker.");
  return caps;
}

inline bool TrainingPlacementNeedsTls(const TrainingPlacement &placement) {
  return placement.mode == "joint" && placement.workers.size() > 1;
}

inline std::filesystem::path TrainingWorkerRoot(const nlohmann::json &caps) {
  const auto root = caps.value("storage_root",
                              caps.value("capacity_summary", nlohmann::json::object())
                                  .value("storage_root", std::string{}));
  const std::filesystem::path path(root);
  if (!path.is_absolute() || path.lexically_normal() == path.root_path())
    throw std::invalid_argument("Set a storage root on each training worker.");
  return path;
}

inline std::string TrainingGroupWorkspace(const nlohmann::json &caps,
                                          const std::string &job_id) {
  return (TrainingWorkerRoot(caps) / "training" / "groups" / job_id).string();
}

inline nlohmann::json TrainingMemberReport(const HostAssignment &member) {
  const auto progress = nlohmann::json::parse(member.progress_json, nullptr, false);
  return progress.is_object() ? progress.value("report", nlohmann::json::object())
                              : nlohmann::json::object();
}

inline std::optional<HostAssignment> TrainingMemberProbe(
    ControllerStore &store, const HostAssignment &member, const std::string &job_id) {
  std::optional<HostAssignment> latest;
  for (const auto &probe : store.LoadHostAssignments(
           member.node_name, std::nullopt, "training-reconcile:" + job_id)) {
    if (probe.assignment_type != "model-training-control")
      continue;
    const auto request = nlohmann::json::parse(probe.desired_state_json);
    if (request.value("assignment_id", 0) == member.id &&
        (!latest || latest->id < probe.id))
      latest = probe;
  }
  return latest;
}

inline nlohmann::json TrainingMemberProbeResult(const HostAssignment &probe) {
  const auto progress = nlohmann::json::parse(probe.progress_json, nullptr, false);
  return progress.is_object() ? progress.value("probe", nlohmann::json::object())
                              : nlohmann::json::object();
}

inline bool TrainingMemberConfirmedClosed(ControllerStore &store,
                                          const HostAssignment &member,
                                          const std::string &job_id) {
  if (TrainingAssignmentActive(member.status))
    return false;
  if (member.attempt_count == 0 || member.status == HostAssignmentStatus::Applied ||
      TrainingAssignmentClosed(member))
    return true;
  const auto probe = TrainingMemberProbe(store, member, job_id);
  if (!probe || probe->status != HostAssignmentStatus::Applied)
    return false;
  const auto result = TrainingMemberProbeResult(*probe);
  const auto state = result.value("state", std::string{});
  return result.value("assignment_id", 0) == member.id &&
         result.value("job_id", std::string{}) == job_id &&
         !result.value("running", true) &&
         (state == "absent" || state == "exited" || state == "finished");
}

inline int QueueTrainingMemberProbe(ControllerStore &store,
                                    const HostAssignment &member,
                                    const std::string &job_id) {
  if (const auto prior = TrainingMemberProbe(store, member, job_id);
      prior && TrainingAssignmentActive(prior->status))
    return prior->id;
  HostAssignment probe;
  probe.node_name = member.node_name;
  probe.plane_name = "training-reconcile:" + job_id;
  probe.assignment_type = "model-training-control";
  probe.desired_generation = 1;
  for (const auto &old : store.LoadHostAssignments(probe.node_name, std::nullopt, probe.plane_name))
    probe.desired_generation = std::max(probe.desired_generation, old.desired_generation + 1);
  probe.desired_state_json = nlohmann::json{
      {"action", "reconcile"}, {"job_id", job_id}, {"node_name", member.node_name},
      {"output_root", nlohmann::json::parse(member.desired_state_json).at("output_root")},
      {"assignment_id", member.id}}.dump();
  return store.EnsureHostAssignment(probe);
}

struct TrainingGroupCheckpoint {
  std::optional<int> joint_step;
};

inline std::optional<int> TrainingCheckpointStep(const nlohmann::json &checkpoint) {
  constexpr std::string_view prefix = "checkpoint-";
  if (!checkpoint.is_object() || checkpoint.value("resumable", false) != true ||
      !checkpoint.contains("path") || !checkpoint.at("path").is_string())
    return std::nullopt;
  const auto name = std::filesystem::path(
      checkpoint.at("path").get_ref<const std::string &>()).filename().string();
  if (!name.starts_with(prefix))
    return std::nullopt;
  int step = 0;
  const auto end = name.data() + name.size();
  const auto parsed = std::from_chars(name.data() + prefix.size(), end, step);
  if (parsed.ec != std::errc{} || parsed.ptr != end || step <= 0 ||
      name != std::string(prefix) + std::to_string(step))
    return std::nullopt;
  return step;
}

inline std::optional<TrainingGroupCheckpoint> SelectTrainingGroupCheckpoint(
    ControllerStore &store, const ModelTrainingJobRecord &job,
    const TrainingPlacement &placement) {
  std::set<int> common;
  std::optional<int> generation;
  for (const auto &worker : placement.workers) {
    const auto member = LatestTrainingAssignment(store, worker.node_name, job.id);
    if (!member || !TrainingMemberConfirmedClosed(store, *member, job.id) ||
        (generation && *generation != member->desired_generation))
      return std::nullopt;
    const auto checkpoints =
        TrainingMemberReport(*member).value("checkpoints", nlohmann::json::array());
    std::set<int> steps;
    for (const auto &checkpoint : checkpoints)
      if (const auto step = TrainingCheckpointStep(checkpoint))
        steps.insert(*step);
    if (steps.empty())
      return std::nullopt;
    if (placement.mode == "joint") {
      if (!generation) {
        common = std::move(steps);
      } else {
        std::set<int> intersection;
        std::set_intersection(common.begin(), common.end(), steps.begin(), steps.end(),
                              std::inserter(intersection, intersection.end()));
        common = std::move(intersection);
      }
      if (common.empty())
        return std::nullopt;
    }
    generation = member->desired_generation;
  }
  return TrainingGroupCheckpoint{
      common.empty() ? std::nullopt : std::optional<int>(*common.rbegin())};
}

inline bool TrainingGroupCheckpointAvailable(ControllerStore &store,
                                            const ModelTrainingJobRecord &job,
                                            const TrainingPlacement &placement) {
  return SelectTrainingGroupCheckpoint(store, job, placement).has_value();
}

inline bool ReconcileTrainingGroup(ControllerStore &store,
                                   ModelTrainingJobRecord &job) {
  const auto placement = ReadTrainingPlacement(nlohmann::json::parse(job.training_config_json));
  if (!placement)
    return false;
  if (job.status != "queued" && job.status != "running" && job.status != "stopping")
    return true;
  std::string error;
  bool failed = false;
  bool stopped = job.status == "stopping";
  int generation = 0;
  for (const auto &worker : placement->workers) {
    const auto member = LatestTrainingAssignment(store, worker.node_name, job.id);
    if (!member || TrainingAssignmentActive(member->status) ||
        (generation != 0 && generation != member->desired_generation))
      return true;
    generation = member->desired_generation;
    const auto report = TrainingMemberReport(*member);
    const auto status = report.value("status", std::string("completed"));
    stopped |= status == "stopped";
    if (member->status != HostAssignmentStatus::Applied || status == "failed") {
      failed = true;
      if (error.empty())
        error = worker.node_name + ": " + report.value("error_message", member->status_message);
    }
  }
  // An explicit stop wins when a worker had to terminate through its failure path.
  job.status = job.status == "stopping" ? "stopped"
              : failed ? "failed" : stopped ? "stopped" : "completed";
  job.phase = job.status;
  job.error_message = job.status == "failed" ? error : "";
  job.updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(job);
  return true;
}

} // namespace naim::controller
