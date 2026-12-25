#pragma once

#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "naim/control/infra/controller_time_support.h"
#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim::controller {

inline std::string LoraPeer(const nlohmann::json &config) {
  if (config.contains("lora_peer_node") && !config.at("lora_peer_node").is_string())
    throw std::invalid_argument("Select the second LoRA node by name.");
  return config.value("lora_peer_node", std::string{});
}

inline void ValidateLoraPair(const nlohmann::json &config,
                             std::string_view primary,
                             std::string_view method) {
  const auto peer = LoraPeer(config);
  if (peer.empty())
    return;
  if (method != "sft_lora" || config.value("dry_run", false) ||
      config.contains("executor_manifest"))
    throw std::invalid_argument("Two-node training requires an active LoRA job.");
  if (primary.empty() || primary == peer)
    throw std::invalid_argument("Select two distinct execution nodes for LoRA.");
  const auto devices = config.value("gpu_ids", nlohmann::json::array());
  if (!devices.is_array() || devices.size() != 1 || !devices[0].is_string() ||
      devices[0].get_ref<const std::string &>().empty() ||
      (config.contains("lora_peer_gpu") &&
       (!config.at("lora_peer_gpu").is_string() ||
        config.at("lora_peer_gpu").get_ref<const std::string &>().empty())))
    throw std::invalid_argument("Select one GPU on each execution node for LoRA.");
}

inline nlohmann::json LoraHostCapabilities(ControllerStore &store,
                                          const std::string &node) {
  const auto host = store.LoadRegisteredHost(node);
  if (!host || host->registration_state != "registered" ||
      host->session_state != "connected")
    throw std::invalid_argument("Select connected registered LoRA workers.");
  const auto capabilities = nlohmann::json::parse(host->capabilities_json);
  if (capabilities.value("runtime_capabilities", nlohmann::json::object())
          .value("training_lora_pair", 0) != 1)
    throw std::invalid_argument(
        "Configure the two-node LoRA profile on both workers.");
  return capabilities;
}

inline std::string LoraPeerWorkspace(ControllerStore &store,
                                     const std::string &peer,
                                     const std::string &id) {
  const auto capabilities = LoraHostCapabilities(store, peer);
  const auto root = capabilities.value(
      "storage_root", capabilities.value("capacity_summary", nlohmann::json::object())
                          .value("storage_root", std::string{}));
  if (!std::filesystem::path(root).is_absolute())
    throw std::invalid_argument("The LoRA peer must have a storage root.");
  return (std::filesystem::path(root) / "training" / "lora-peers" / id).string();
}

inline std::optional<HostAssignment>
LatestTrainingAssignment(ControllerStore &store, const std::string &node,
                         const std::string &job_id) {
  std::optional<HostAssignment> latest;
  for (const auto &assignment :
       store.LoadHostAssignments(node, std::nullopt, "training:" + job_id))
    if (assignment.assignment_type == "model-training-run" &&
        (!latest || assignment.id > latest->id))
      latest = assignment;
  return latest;
}

inline bool TrainingAssignmentActive(HostAssignmentStatus state) {
  return state == HostAssignmentStatus::Held ||
         state == HostAssignmentStatus::Pending ||
         state == HostAssignmentStatus::Claimed;
}

inline bool LoraPeerAssignment(const nlohmann::json &payload) {
  return payload.value("lora_group", nlohmann::json::object()).value("rank", 0) == 1;
}

inline bool ReconcileLoraTrainingJob(ControllerStore &store,
                                    ModelTrainingJobRecord &job) {
  const auto peer = LoraPeer(nlohmann::json::parse(job.training_config_json));
  if (peer.empty())
    return false;
  if (job.status != "queued" && job.status != "running" && job.status != "stopping")
    return true;
  const auto primary = LatestTrainingAssignment(store, job.node_name, job.id);
  const auto secondary = LatestTrainingAssignment(store, peer, job.id);
  if (!primary || !secondary ||
      primary->desired_generation != secondary->desired_generation ||
      TrainingAssignmentActive(primary->status) ||
      TrainingAssignmentActive(secondary->status))
    return true;
  const auto failed = primary->status != HostAssignmentStatus::Applied
                          ? &*primary
                          : (secondary->status != HostAssignmentStatus::Applied
                                 ? &*secondary : nullptr);
  if (failed) {
    job.status = job.status == "stopping" ? "stopped" : "failed";
    job.error_message = job.status == "failed" ? failed->status_message : "";
  } else {
    const auto progress = nlohmann::json::parse(primary->progress_json, nullptr, false);
    const auto report = progress.is_object()
                            ? progress.value("report", nlohmann::json::object())
                            : nlohmann::json::object();
    job.status = report.is_object() ? report.value("status", "completed") : "completed";
    job.error_message.clear();
  }
  job.phase = job.status;
  job.updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(job);
  return true;
}

} // namespace naim::controller
