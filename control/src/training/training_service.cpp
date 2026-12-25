#include "training_dataset_files.h"
#include "naim/control/training/training_access.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_controller_checks.h"
#include "naim/control/training/training_credentials.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_lora_pair.h"
#include "naim/control/training/training_placement.h"
#include "naim/control/training/training_native_artifacts.h"
#include "naim/control/training/training_ownership.h"
#include "naim/control/training/training_recovery.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_workflow_catalog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

using nlohmann::json;

namespace naim::controller {
namespace {

// Serialize run controls with job submission in this controller process.
// Workers update their job rows independently; the run control latch is
// durable.
std::recursive_mutex training_run_mutex;

// Direct requests may not override node policy. The workflow supplies its
// runtime settings internally. Registered executor images are checked against
// the approved manifest by CreateJob.
std::optional<ServiceResult> CheckRuntimeOverrides(const TrainingCaller& caller,
                                                    const std::string& db_path,
                                                    const json& body,
                                                    bool registered_executor) {
  if (!caller.credentials()) return std::nullopt;
  const auto restricted = [](const json& settings, bool allow_image) {
    // Empty strings select the node image and the job-local budget ledger.
    const auto overrides = [&](const char* key) {
      return settings.contains(key) && settings.at(key) != "";
    };
    return (!allow_image && overrides("training_image")) ||
           overrides("gpu_budget_path") ||
           (settings.contains("trust_remote_code") && settings.at("trust_remote_code") != false);
  };
  if (!restricted(body, false) &&
      (!body.contains("training_config") ||
       !restricted(body.at("training_config"), registered_executor))) {
    return std::nullopt;
  }
  if (TrainingAccess::Check(db_path, caller, TrainingAccess::Need::AdministratorChange)) {
    return ServiceResult{ServiceOutcome::Forbidden,
                         {{"status", "forbidden"},
                          {"message", "Use the node defaults or an approved executor. "
                                      "Only administrators can change training runtime settings."}}};
  }
  return std::nullopt;
}

bool ActiveTrainingStatus(const std::string &status) {
  return status == "queued" || status == "running" || status == "stopping";
}

std::string Trim(std::string value) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.erase(value.begin());
  }
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  return value;
}

std::string ReadString(const json& value, const std::string& key) {
  if (!value.contains(key) || !value.at(key).is_string()) {
    return {};
  }
  return Trim(value.at(key).get<std::string>());
}

std::string GenerateTrainingJobId() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto micros =
      std::chrono::duration_cast<std::chrono::microseconds>(now).count();
  return "train-" + std::to_string(micros);
}

bool IsAllowedMethod(const std::string& method) {
  return method == "executor_run" || method == "sft_lora" || method == "sft_qlora" || method == "sft_evaluate" ||
         method == "ctc_head" || method == "ctc_lora" || method == "ctc_cache" ||
         method == "ctc_evaluate" || method == "ctc_calibrate" || method == "ctc_audit" || method == "punctuation_head" || method == "dataset_prepare";
}

bool IsRunnerMethodPair(const std::string &profile, const std::string &method) {
  return (profile == "naim-executor" && (method == "executor_run" || method == "dataset_prepare")) ||
         (profile == "hf-trl-sft" &&
          (method == "sft_lora" || method == "sft_qlora" || method == "sft_evaluate")) ||
         (profile == "hf-audio-ctc" &&
          (method == "ctc_head" || method == "ctc_lora" || method == "ctc_cache" || method == "ctc_evaluate" || method == "ctc_calibrate" || method == "ctc_audit")) ||
         (profile == "speech-data" && method == "dataset_prepare") ||
         (profile == "hf-audio-punct" && method == "punctuation_head");
}

json TrainingAssignmentPayload(ControllerStore &store,
                               const ModelTrainingJobRecord &job) {
  json payload{{"job_id", job.id},
              {"method", job.method},
              {"runner_profile", job.runner_profile},
              {"base_model_path", job.base_model_path},
              {"dataset_source", job.dataset_source},
              {"dataset_format", job.dataset_format},
              {"output_root", job.output_root},
              {"adapter_artifact_path", job.adapter_artifact_path},
              {"training_config", json::parse(job.training_config_json)}};
  auto &config = payload.at("training_config");
  config.erase("training_gpu_backend");
  if (job.method == "dataset_prepare" || config.value("dry_run", false) ||
      config.value("gpu_ids", json::array()).empty())
    return payload;
  if (const auto observation = store.LoadHostObservation(job.node_name);
      observation && !observation->gpu_telemetry_json.empty()) {
    // Backend selection comes from the node report. Hostd checks its local
    // device mapping again before giving any GPU to the container.
    try {
      const auto gpu = naim::DeserializeGpuTelemetryJson(observation->gpu_telemetry_json);
      if (gpu.ReportedBackend() == "rocm") {
        payload["training_gpu_backend"] = "rocm";
      } else if (gpu.ReportedBackend() == "vulkan") {
        // Vulkan reports render paths, whose order need not match ROCr.
        // Hostd must match each advertised path to an AMD KFD device.
        auto selected = config.at("gpu_ids");
        for (auto &id : selected) {
          if (id == "0" && gpu.devices.size() == 1 &&
              gpu.devices.front().gpu_device.starts_with("/dev/dri/renderD"))
            id = gpu.devices.front().gpu_device;
          if (!id.is_string())
            return payload;
          const auto &path = id.get_ref<const std::string &>();
          if (!path.starts_with("/dev/dri/renderD") ||
              std::none_of(gpu.devices.begin(), gpu.devices.end(),
                           [&](const auto &device) { return device.gpu_device == path; }))
            return payload;
        }
        config["gpu_ids"] = std::move(selected);
        payload["training_gpu_backend"] = "rocm";
      }
    } catch (const json::exception &) {
      // Unreadable telemetry supplies no backend selection.
    }
  }
  return payload;
}

int NextTrainingGeneration(ControllerStore &store,
                           const ModelTrainingJobRecord &job) {
  int generation = 0;
  for (const auto &assignment : store.LoadHostAssignments(
           job.node_name, std::nullopt, "training:" + job.id)) {
    generation = std::max(generation, assignment.desired_generation);
  }
  return generation + 1;
}

void ReconcileTrainingJob(ControllerStore& store, ModelTrainingJobRecord& job) {
  if (!ActiveTrainingStatus(job.status)) return;
  if (ReconcileTrainingGroup(store, job) || ReconcileLoraTrainingJob(store, job))
    return;
  const auto latest = LatestTrainingAssignment(store, job.node_name, job.id);
  if (!latest)
    return;
  if (latest->status == HostAssignmentStatus::Failed || latest->status == HostAssignmentStatus::Superseded) {
    job.status = job.phase = "failed";
    job.error_message = latest->status_message;
  } else if (latest->status == HostAssignmentStatus::Applied) {
    const auto progress = json::parse(latest->progress_json, nullptr, false);
    const auto report = progress.is_object() ? progress.value("report", json::object()) : json::object();
    job.status = job.phase = report.value("status", std::string("completed"));
    job.error_message.clear();
  } else return;
  job.updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(job);
}

void ReserveStandaloneTrainingGroup(ControllerStore &store,
                                    const ModelTrainingJobRecord &job,
                                    const TrainingPlacement &placement,
                                    int owner, json &config, int generation) {
  const auto duration = config.value("training_group_requested_seconds",
                                    config.value("max_runtime_seconds", 3600.0));
  if (!std::isfinite(duration) || duration < 10 || duration > 604800)
    throw std::invalid_argument("Set a training-group time limit between 10 seconds and 7 days.");
  const auto cap = config.value("gpu_budget_hours", placement.world_size * duration / 3600);
  TrainingBudgetLedger ledger(store.db_path());
  const auto run = "training-job/" + job.id;
  const auto budget = ledger.CreateForRun(
      "Training group " + job.id, cap, owner, owner, run).at("id");
  const auto allowance = std::min(
      static_cast<std::int64_t>(duration * 1000),
      ledger.AvailableForRun(budget, run, cap) / placement.world_size);
  if (allowance < 10000)
    throw TrainingBudgetConflict("The job does not have ten seconds of GPU time on every worker.");
  const auto leases = ledger.ReserveGroup(
      budget, run + "/" + std::to_string(generation), run, job.id,
      GroupLeaseMembers(placement), allowance);
  SetGroupLeases(config, budget, leases);
  config["training_group_requested_seconds"] = duration;
  config["max_runtime_seconds"] = std::min(duration, allowance / 1000.0);
}

void ResolveGroupExecutorWorker(ControllerStore &store, const ModelTrainingJobRecord &job,
                                const nlohmann::json &caps, json &settings) {
  const auto manifest = settings.at("executor_manifest");
  const auto binding = TrainingExecutorOperation(
      json::array({manifest}), "runtime." + manifest.at("id").get<std::string>() +
                                  "." + settings.at("executor_operation").get<std::string>());
  const auto &operation = binding.at("operation");
  const auto &parameters = settings.at("executor_parameters");
  settings.erase("executor_credential_envelope");
  if (const auto sealed = ResolveTrainingCredential(
          store, job.node_name, operation, parameters); !sealed.is_null())
    settings["executor_credential_envelope"] = sealed;
  if (operation.contains("native_source_parameter"))
    settings["native_source"] = ResolveTrainingNativeArtifactSource(
        store, parameters.at(operation.at("native_source_parameter").get<std::string>()),
        job.node_name);
  settings["executor_mounts"] =
      TrainingExecutorMounts(operation, parameters, TrainingWorkerRoot(caps).string());
  settings.erase("executor_files");
  auto inputs = settings.at("executor_inputs");
  PrepareTrainingExecutorInputs(store, job.node_name, job.output_root, inputs, settings, true);
  settings["executor_inputs"] = std::move(inputs);
}

std::vector<HostAssignment> BuildTrainingGroupAssignments(
    ControllerStore &store, const ModelTrainingJobRecord &job,
    const TrainingPlacement &placement, const json &config,
    const HostAssignment &initial, bool workflow_inputs) {
  std::vector<HostAssignment> assignments;
  const auto &leases = config.at("training_group_lease_ids");
  const auto &workers = config.at("training_placement").at("workers");
  const auto id = job.id + ":" + std::to_string(initial.desired_generation);
  int offset = 0;
  for (std::size_t index = 0; index < placement.workers.size(); ++index) {
    const auto &worker = placement.workers[index];
    const auto caps = TrainingWorkerCapabilities(store, worker.node_name, TrainingPlacementNeedsTls(placement));
    auto local = job;
    local.node_name = worker.node_name;
    auto settings = config;
    settings.erase("training_group_lease_ids");
    settings.erase("training_resume_job_id");
    settings.erase("gpu_budget_path");
    settings.erase("gpu_budget_hours");
    settings["gpu_ids"] = worker.gpu_ids;
    settings["gpu_lease_id"] = leases.at(index);
    if (index != 0) {
      local.output_root = TrainingGroupWorkspace(caps, job.id);
      local.adapter_artifact_path =
          (std::filesystem::path(local.output_root) / "adapter").string();
      settings.erase("storage_publication");
      settings.erase("previous_output_root");
      if (config.contains("training_resume_job_id")) {
        const auto previous = LatestTrainingAssignment(
            store, worker.node_name, config.at("training_resume_job_id"));
        if (!previous)
          throw std::invalid_argument("The independent worker has no retained workspace.");
        settings["previous_output_root"] =
            json::parse(previous->desired_state_json).at("output_root");
      }
      if (job.runner_profile == "naim-executor")
        ResolveGroupExecutorWorker(store, local, caps, settings);
      else {
        for (const auto *key : {"dataset_artifact", "dataset_sources", "dataset_recipe",
                                "executor_archives"})
          settings.erase(key);
      }
    }
    local.training_config_json = settings.dump();
    auto payload = TrainingAssignmentPayload(store, local);
    payload["training_group"] = {
        {"id", id}, {"mode", placement.mode}, {"workers", workers},
        {"node_index", index}, {"world_size", placement.world_size}, {"rank_offset", offset}};
    if (workflow_inputs && (index == 0 || job.runner_profile == "naim-executor"))
      payload["controller_workflow_inputs"] = true;
    auto assignment = initial;
    assignment.node_name = worker.node_name;
    assignment.desired_state_json = payload.dump();
    assignments.push_back(std::move(assignment));
    offset += static_cast<int>(worker.gpu_ids.size());
  }
  return assignments;
}

void QueueTrainingRun(ControllerStore &store, const ModelTrainingJobRecord &job,
                      const std::string &artifacts_root,
                      HostAssignmentStatus initial_status = HostAssignmentStatus::Pending,
                      bool workflow_inputs = false) {
  HostAssignment assignment;
  assignment.node_name = job.node_name;
  assignment.plane_name = "training:" + job.id;
  assignment.desired_generation = NextTrainingGeneration(store, job);
  assignment.assignment_type = "model-training-run";
  assignment.status = initial_status;
  auto desired = TrainingAssignmentPayload(store, job);
  if (workflow_inputs)
    desired["controller_workflow_inputs"] = true;
  assignment.desired_state_json = desired.dump();
  assignment.artifacts_root = artifacts_root;
  const auto config = json::parse(job.training_config_json);
  if (const auto placement = ReadTrainingPlacement(config)) {
    const auto assignments = BuildTrainingGroupAssignments(
        store, job, *placement, config, assignment, workflow_inputs);
    store.EnqueueHostAssignments(assignments, "queue training group");
    return;
  }
  const auto peer = LoraPeer(config);
  if (peer.empty()) {
    if (job.id.starts_with("wf-"))
      store.EnsureHostAssignment(assignment);
    else
      store.EnqueueHostAssignments({assignment}, "queue training job");
    return;
  }

  json group{{"id", job.id + ":" + std::to_string(assignment.desired_generation)},
             {"rank", 0}, {"world_size", 2},
             {"primary_node", job.node_name}, {"peer_node", peer}};
  desired["lora_group"] = group;
  assignment.desired_state_json = desired.dump();

  auto peer_job = job;
  peer_job.node_name = peer;
  peer_job.output_root = LoraPeerWorkspace(store, peer, job.id);
  peer_job.adapter_artifact_path =
      (std::filesystem::path(peer_job.output_root) / "adapter").string();
  auto peer_config = config;
  peer_config["gpu_ids"] = json::array({config.value("lora_peer_gpu", std::string("0"))});
  for (const auto *key : {"training_image", "storage_publication",
                          "previous_output_root", "resume_from_checkpoint",
                          "recovery_input", "resume_checkpoint_path",
                          "checkpoint_path", "gpu_lease_id", "dataset_artifact",
                          "dataset_sources", "dataset_recipe", "executor_archives",
                          "gpu_budget_path", "gpu_budget_hours"})
    peer_config.erase(key);
  if (config.contains("lora_peer_gpu_lease_id"))
    peer_config["gpu_lease_id"] = config.at("lora_peer_gpu_lease_id");
  peer_config.erase("lora_peer_gpu_lease_id");
  peer_job.training_config_json = peer_config.dump();
  auto remote = assignment;
  remote.node_name = peer;
  group["rank"] = 1;
  auto remote_payload = TrainingAssignmentPayload(store, peer_job);
  remote_payload["lora_group"] = std::move(group);
  remote.desired_state_json = remote_payload.dump();
  store.EnqueueHostAssignments({assignment, remote}, "queue paired LoRA job");
}

bool IsSupportedDatasetFormat(const std::string& format) {
  return format == "json" || format == "chat_messages" ||
         format == "speech_jsonl" || format == "punctuation_jsonl";
}

std::string ShortPreview(const std::string& value) {
  constexpr std::size_t max_chars = 160;
  if (value.size() <= max_chars) {
    return value;
  }
  std::size_t end = max_chars;
  while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80) --end;
  return value.substr(0, end) + "...";
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

bool LooksLikeEmail(const std::string& value) {
  const auto at = value.find('@');
  if (at == std::string::npos || at == 0 || at + 1 >= value.size()) {
    return false;
  }
  return value.find('.', at + 1) != std::string::npos;
}

bool LooksLikeSecret(const std::string& value) {
  const std::string lower = LowerAscii(value);
  return lower.find("api_key") != std::string::npos ||
         lower.find("apikey") != std::string::npos ||
         lower.find("secret") != std::string::npos ||
         lower.find("password") != std::string::npos ||
         lower.find("authorization: bearer") != std::string::npos ||
         lower.find("-----begin ") != std::string::npos ||
         value.find("sk-") != std::string::npos ||
         value.find("ghp_") != std::string::npos ||
         value.find("xoxb-") != std::string::npos;
}

void AddCheck(
    json& checks,
    const std::string& severity,
    const std::string& code,
    const std::string& message);

void AddDatasetQualityChecks(
    json& checks,
    json& summary,
    const std::vector<std::string>& sample_texts) {
  std::set<std::string> unique_texts;
  std::size_t duplicate_rows = 0;
  std::size_t short_rows = 0;
  std::size_t long_rows = 0;
  std::size_t secret_like_rows = 0;
  std::size_t email_like_rows = 0;
  for (const auto& text : sample_texts) {
    const std::string trimmed = Trim(text);
    if (trimmed.empty()) {
      continue;
    }
    if (!unique_texts.insert(trimmed).second) {
      ++duplicate_rows;
    }
    if (trimmed.size() < 8) {
      ++short_rows;
    }
    if (trimmed.size() > 8000) {
      ++long_rows;
    }
    if (LooksLikeSecret(trimmed)) {
      ++secret_like_rows;
    }
    if (LooksLikeEmail(trimmed)) {
      ++email_like_rows;
    }
  }
  summary["quality"] = json{
      {"duplicate_rows_in_sample", duplicate_rows},
      {"short_rows_in_sample", short_rows},
      {"long_rows_in_sample", long_rows},
      {"secret_like_rows_in_sample", secret_like_rows},
      {"email_like_rows_in_sample", email_like_rows}};
  if (duplicate_rows > 0) {
    AddCheck(checks, "warning", "dataset_duplicates", "sample contains duplicate text rows.");
  }
  if (short_rows > 0) {
    AddCheck(checks, "warning", "dataset_short_rows", "sample contains very short rows; check dataset quality.");
  }
  if (long_rows > 0) {
    AddCheck(checks, "warning", "dataset_long_rows", "sample contains very long rows; consider chunking before training.");
  }
  if (secret_like_rows > 0) {
    AddCheck(checks, "warning", "dataset_secret_like", "sample contains secret-like strings; review before training.");
  }
  if (email_like_rows > 0) {
    AddCheck(checks, "warning", "dataset_email_like", "sample contains email-like strings; review privacy before training.");
  }
}

bool IsTerminalStatus(const std::string& status) {
  return status == "completed" || status == "failed" || status == "stopped";
}

std::uint64_t QueryUint64(
    const std::map<std::string, std::string>& query,
    const std::string& key,
    std::uint64_t fallback) {
  const auto it = query.find(key);
  if (it == query.end() || it->second.empty()) {
    return fallback;
  }
  return static_cast<std::uint64_t>(std::stoull(it->second));
}

std::size_t QuerySize(
    const std::map<std::string, std::string>& query,
    const std::string& key,
    std::size_t fallback) {
  const auto it = query.find(key);
  if (it == query.end() || it->second.empty()) {
    return fallback;
  }
  return static_cast<std::size_t>(std::stoull(it->second));
}

json BuildTrainingPresets() {
  return json::array(
      {json{{"id", "lora_quick_smoke"},
            {"label", "LoRA quick smoke"},
            {"description", "Fast validation run for model, dataset, runtime "
                            "image, and output path."},
            {"method", "sft_lora"},
            {"runner_profile", "hf-trl-sft"},
            {"dataset_format", "json"},
            {"training_config",
             json{{"dry_run", false},
                  {"dataset_text_field", "text"},
                  {"max_seq_length", 64},
                  {"per_device_train_batch_size", 1},
                  {"gradient_accumulation_steps", 1},
                  {"num_train_epochs", 1},
                  {"learning_rate", 0.0001},
                  {"logging_steps", 1},
                  {"save_steps", 5},
                  {"save_total_limit", 1},
                  {"device_map", "auto"}}}},
       json{{"id", "lora_small_dataset"},
            {"label", "LoRA small dataset"},
            {"description", "Conservative default for small SFT datasets."},
            {"method", "sft_lora"},
            {"runner_profile", "hf-trl-sft"},
            {"dataset_format", "json"},
            {"training_config",
             json{{"dry_run", false},
                  {"dataset_text_field", "text"},
                  {"max_seq_length", 2048},
                  {"per_device_train_batch_size", 1},
                  {"gradient_accumulation_steps", 8},
                  {"num_train_epochs", 1},
                  {"learning_rate", 0.0002},
                  {"logging_steps", 1},
                  {"save_steps", 100},
                  {"save_total_limit", 2},
                  {"device_map", "auto"}}}},
       json{{"id", "chat_messages_sft"},
            {"label", "Chat messages SFT"},
            {"description", "Conversational JSONL with messages arrays "
                            "normalized by NAIM before TRL."},
            {"method", "sft_lora"},
            {"runner_profile", "hf-trl-sft"},
            {"dataset_format", "chat_messages"},
            {"training_config",
             json{{"dry_run", false},
                  {"messages_field", "messages"},
                  {"dataset_text_field", "text"},
                  {"max_seq_length", 2048},
                  {"per_device_train_batch_size", 1},
                  {"gradient_accumulation_steps", 8},
                  {"num_train_epochs", 1},
                  {"learning_rate", 0.0002},
                  {"logging_steps", 1},
                  {"save_steps", 100},
                  {"save_total_limit", 2},
                  {"device_map", "auto"}}}},
       json{{"id", "qlora_memory_saver"},
            {"label", "QLoRA memory saver"},
            {"description", "4-bit loading path for tighter GPU memory budgets."},
            {"method", "sft_qlora"},
            {"runner_profile", "hf-trl-sft"},
            {"dataset_format", "json"},
            {"training_config",
             json{{"dry_run", false},
                  {"dataset_text_field", "text"},
                  {"max_seq_length", 2048},
                  {"per_device_train_batch_size", 1},
                  {"gradient_accumulation_steps", 16},
                  {"num_train_epochs", 1},
                  {"learning_rate", 0.0002},
                  {"logging_steps", 1},
                  {"save_steps", 100},
                  {"save_total_limit", 2},
                  {"device_map", "auto"}}}},
       json{{"id", "dry_run_contract"},
            {"label", "Dry-run contract"},
            {"description", "No real training; validates controller, hostd, "
                            "mounts, and artifact writing."},
            {"method", "sft_lora"},
            {"runner_profile", "hf-trl-sft"},
            {"dataset_format", "json"},
            {"training_config",
             json{{"dry_run", true},
                  {"dataset_text_field", "text"},
                  {"max_seq_length", 64},
                  {"per_device_train_batch_size", 1},
                  {"gradient_accumulation_steps", 1},
                  {"num_train_epochs", 1},
                  {"learning_rate", 0.0001},
                  {"logging_steps", 1},
                  {"save_steps", 5},
                  {"save_total_limit", 1},
                  {"device_map", "auto"}}}}});
}

void AddCheck(json& checks, const std::string& severity, const std::string& code, const std::string& message) {
  checks.push_back(json{{"severity", severity}, {"code", code}, {"message", message}});
}

json InspectDatasetSample(
    const std::string& artifacts_root,
    bool preflight,
    json& checks,
    const std::string& dataset_source,
    const std::string& dataset_format,
    const json& training_config) {
  json summary = json{{"source", dataset_source}, {"format", dataset_format}};
  if (dataset_source.empty()) {
    summary["available"] = false;
    return summary;
  }
  std::filesystem::path dataset_path(dataset_source);
  if (preflight && !dataset_path.is_absolute()) {
    AddCheck(checks, "warning", "dataset_relative_path",
             "The controller skipped the dataset sample. Use an absolute path "
             "under <artifacts_root>/training-dataset-sources/ for controller sampling.");
    summary["available"] = false;
    summary["reason"] = "relative_path";
    return summary;
  }
  LocalDataset dataset;
  try {
    dataset = OpenDataset(artifacts_root, dataset_source, DatasetUse::Inspect);
  } catch (const DatasetPathPolicyError& error) {
    if (!preflight) throw;
    AddCheck(checks, "warning", "dataset_path_policy",
             "The controller skipped the dataset sample. " + std::string(error.what()) +
                 " To inspect a dataset on a node, send datasets/inspect with "
                 "node_name and the path on that node.");
    summary["available"] = false;
    summary["reason"] = "path_policy";
    return summary;
  } catch (const DatasetPathError&) {
    if (!preflight) throw;
    AddCheck(checks, "info", "dataset_not_local",
             "dataset_source is not readable by the controller; hostd will "
             "validate it on the target node.");
    summary["available"] = false;
    summary["reason"] = "not_local";
    return summary;
  }
  if (dataset.directory) {
    AddCheck(checks, "info", "dataset_directory",
             "dataset_source is a directory; runtime loader must support the "
             "selected format.");
    summary["available"] = true;
    summary["kind"] = "directory";
    return summary;
  }
  summary["available"] = true;
  summary["kind"] = "file";
  summary["bytes"] = dataset.bytes;
  auto& input = dataset.input;
  const std::string text_field = training_config.value("dataset_text_field", std::string{"text"});
  const std::string messages_field = training_config.value("messages_field", std::string{"messages"});
  const bool auto_format = dataset_format.empty() || dataset_format == "auto";
  summary["text_field"] = text_field;
  summary["messages_field"] = messages_field;
  std::string line;
  std::size_t rows = 0;
  std::size_t valid_rows = 0;
  std::size_t total_rows = 0;
  std::size_t invalid_rows = 0;
  std::size_t text_rows = 0;
  std::size_t messages_rows = 0;
  json preview_rows = json::array();
  std::vector<std::string> sample_texts;
  while (std::getline(input, line)) {
    if (Trim(line).empty()) {
      continue;
    }
    ++total_rows;
    if (rows >= 20) {
      continue;
    }
    ++rows;
    const json row = json::parse(line, nullptr, false);
    if (row.is_discarded() || !row.is_object()) {
      ++invalid_rows;
      continue;
    }
    const bool has_text = row.contains(text_field) && row.at(text_field).is_string();
    const bool has_messages = row.contains(messages_field) && row.at(messages_field).is_array();
    const bool has_audio =
        row.contains("audio_path") && row.at("audio_path").is_string() &&
        !row.at("audio_path").get<std::string>().empty() &&
        row.contains("language") && row.at("language").is_string();
    if (has_text) {
      ++text_rows;
      sample_texts.push_back(row.at(text_field).get<std::string>());
    }
    if (has_messages) {
      ++messages_rows;
      for (const auto& message : row.at(messages_field)) {
        if (message.is_object() &&
            message.contains("content") &&
            message.at("content").is_string()) {
          sample_texts.push_back(message.at("content").get<std::string>());
        }
      }
    }
    if (preview_rows.size() < 3) {
      json preview{{"line", total_rows}};
      if (has_text && has_audio) {
        preview["shape"] = "speech_jsonl";
        preview["audio_path"] = row.at("audio_path");
        preview["language"] = row.at("language");
        preview["text"] = ShortPreview(row.at(text_field).get<std::string>());
      } else if (has_text) {
        preview["shape"] = "text";
        preview["text"] = ShortPreview(row.at(text_field).get<std::string>());
      } else if (has_messages) {
        preview["shape"] = "chat_messages";
        preview["messages"] = row.at(messages_field).size();
        if (!row.at(messages_field).empty() && row.at(messages_field).front().is_object()) {
          const json& message = row.at(messages_field).front();
          if (message.contains("content") && message.at("content").is_string()) {
            preview["text"] = ShortPreview(message.at("content").get<std::string>());
          }
        }
      } else {
        preview["shape"] = "unknown";
      }
      preview_rows.push_back(std::move(preview));
    }
    if (auto_format) {
      if (has_text || has_messages) {
        ++valid_rows;
      } else {
        ++invalid_rows;
      }
    } else if (dataset_format == "speech_jsonl") {
      if (has_text && has_audio)
        ++valid_rows;
      else
        ++invalid_rows;
    } else if (dataset_format == "chat_messages") {
      if (has_messages) {
        ++valid_rows;
      } else {
        ++invalid_rows;
      }
    } else if (has_text) {
      ++valid_rows;
    } else {
      ++invalid_rows;
    }
  }
  if (dataset_format == "speech_jsonl")
    summary["detected_format"] = "speech_jsonl";
  summary["total_rows"] = total_rows;
  summary["sampled_rows"] = rows;
  summary["valid_sampled_rows"] = valid_rows;
  summary["invalid_sampled_rows"] = invalid_rows;
  summary["text_rows_in_sample"] = text_rows;
  summary["message_rows_in_sample"] = messages_rows;
  summary["detected_format"] = dataset_format == "speech_jsonl" ? "speech_jsonl" :
      messages_rows > text_rows ? "chat_messages" : (text_rows > 0 ? "json" : "unknown");
  summary["preview_rows"] = std::move(preview_rows);
  if (rows == 0) {
    AddCheck(checks, "error", "dataset_empty", "dataset_source contains no sample rows.");
  } else if (valid_rows == 0) {
    AddCheck(checks, "error", "dataset_shape", "sample rows do not match dataset_format and training_config fields.");
  } else if (valid_rows < rows) {
    AddCheck(checks, "warning", "dataset_partial_shape",
             "some sampled rows do not match dataset_format and "
             "training_config fields.");
  } else {
    AddCheck(checks, "ok", "dataset_sample", "sampled dataset rows match the selected format.");
  }
  if (total_rows > 0 && total_rows < 10) {
    AddCheck(checks, "warning", "dataset_tiny",
             "dataset has fewer than 10 rows; use dry-run or add more examples "
             "before real training.");
  }
  AddDatasetQualityChecks(checks, summary, sample_texts);
  return summary;
}

json BuildRecommendedTrainingConfig(
    const std::string& method,
    const std::string& dataset_format,
    const json& dataset_summary,
    const json& training_config,
    const json& node_profile) {
  json recommended = training_config.is_object() ? training_config : json::object();
  const std::uint64_t row_count = dataset_summary.value("total_rows", std::uint64_t{0});
  const int total_vram_mb = node_profile.value("total_gpu_vram_mb", 0);
  const bool low_vram = total_vram_mb > 0 && total_vram_mb < 16000;
  const bool medium_vram = total_vram_mb >= 16000 && total_vram_mb < 32000;
  const bool memory_saver = method == "sft_qlora";
  if (!recommended.contains("dataset_text_field")) {
    recommended["dataset_text_field"] = "text";
  }
  if (dataset_format == "chat_messages" && !recommended.contains("messages_field")) {
    recommended["messages_field"] = "messages";
  }
  if (!recommended.contains("dry_run")) {
    recommended["dry_run"] = false;
  }
  if (!recommended.contains("device_map")) {
    recommended["device_map"] = "auto";
  }
  if (!recommended.contains("per_device_train_batch_size")) {
    recommended["per_device_train_batch_size"] = 1;
  }
  if (!recommended.contains("gradient_accumulation_steps")) {
    recommended["gradient_accumulation_steps"] =
        memory_saver || low_vram ? 16 : (medium_vram ? 8 : (row_count > 0 && row_count < 500 ? 4 : 8));
  }
  if (!recommended.contains("max_seq_length")) {
    recommended["max_seq_length"] = low_vram ? 512 : (row_count > 0 && row_count < 50 ? 512 : 2048);
  }
  if (!recommended.contains("num_train_epochs")) {
    recommended["num_train_epochs"] = row_count > 0 && row_count < 200 ? 2 : 1;
  }
  if (!recommended.contains("learning_rate")) {
    recommended["learning_rate"] = 0.0002;
  }
  if (!recommended.contains("logging_steps")) {
    recommended["logging_steps"] = 1;
  }
  if (!recommended.contains("save_steps")) {
    recommended["save_steps"] = row_count > 0 && row_count < 500 ? 25 : 100;
  }
  if (!recommended.contains("save_total_limit")) {
    recommended["save_total_limit"] = 2;
  }
  recommended["naim_recommended"] = true;
  return recommended;
}

json BuildRecommendationNotes(
    const std::string& method,
    const json& dataset_summary,
    const json& node_profile) {
  json notes = json::array();
  const std::uint64_t row_count = dataset_summary.value("total_rows", std::uint64_t{0});
  const int total_vram_mb = node_profile.value("total_gpu_vram_mb", 0);
  if (method == "sft_qlora") {
    notes.push_back("QLoRA keeps GPU memory lower, but requires BitsAndBytes "
                    "support in the training image.");
  } else if (total_vram_mb > 0 && total_vram_mb < 16000) {
    notes.push_back("Selected node appears VRAM-constrained; prefer QLoRA or "
                    "keep the recommended shorter sequence length.");
  }
  if (!dataset_summary.value("available", false)) {
    notes.push_back("Dataset is not locally readable by the controller; final "
                    "validation will happen on the selected hostd node.");
  } else if (row_count < 10) {
    notes.push_back("Dataset is tiny; use dry-run first and avoid drawing "
                    "quality conclusions from the result.");
  } else if (row_count < 500) {
    notes.push_back("Small dataset detected; conservative sequence length and "
                    "accumulation are recommended.");
  } else {
    notes.push_back("Dataset has enough rows for the default small SFT recipe.");
  }
  return notes;
}

json BuildFitProfile(
    const std::string& method,
    const json& node_profile,
    const json& recommended_config) {
  const int total_vram_mb = node_profile.value("total_gpu_vram_mb", 0);
  const int free_vram_mb = node_profile.value("free_gpu_vram_mb", 0);
  const int max_seq_length = recommended_config.value("max_seq_length", 0);
  std::string memory_class = "unknown";
  if (total_vram_mb > 0 && total_vram_mb < 16000) {
    memory_class = "low";
  } else if (total_vram_mb >= 16000 && total_vram_mb < 32000) {
    memory_class = "medium";
  } else if (total_vram_mb >= 32000) {
    memory_class = "high";
  }
  std::string risk = "unknown";
  if (total_vram_mb > 0) {
    risk = "normal";
    if (method == "sft_lora" && total_vram_mb < 16000) {
      risk = "high";
    } else if (free_vram_mb > 0 && free_vram_mb < 8000) {
      risk = "elevated";
    }
  }
  return json{
      {"node_name", node_profile.value("node_name", std::string{})},
      {"memory_class", memory_class},
      {"fit_risk", risk},
      {"total_gpu_vram_mb", total_vram_mb},
      {"free_gpu_vram_mb", free_vram_mb},
      {"recommended_method", total_vram_mb > 0 && total_vram_mb < 16000 ? "sft_qlora" : method},
      {"recommended_max_seq_length", max_seq_length}};
}

json BuildTrainingPreflight(
    const std::string& artifacts_root,
    const json& body) {
  json checks = json::array();
  const std::string method = ReadString(body, "method").empty() ? "sft_lora" : ReadString(body, "method");
  const std::string runner_profile =
      ReadString(body, "runner_profile").empty() ? "hf-trl-sft" : ReadString(body, "runner_profile");
  const std::string base_model_path = ReadString(body, "base_model_path");
  const std::string dataset_source = ReadString(body, "dataset_source");
  const std::string dataset_format =
      ReadString(body, "dataset_format").empty() ? "json" : ReadString(body, "dataset_format");
  const std::string node_name = ReadString(body, "node_name");
  const std::string output_root = ReadString(body, "output_root");
  const json training_config =
      body.contains("training_config") && body.at("training_config").is_object()
          ? body.at("training_config")
          : json::object();
  const json node_profile =
      body.contains("node_profile") && body.at("node_profile").is_object()
          ? body.at("node_profile")
          : json::object();
  json dataset_summary = json{
      {"source", dataset_source},
      {"format", dataset_format},
      {"available", false},
      {"reason", dataset_source.empty() ? "missing" : "not_checked"}};

  if (IsAllowedMethod(method)) {
    AddCheck(checks, "ok", "method", "training method is supported.");
  } else {
    AddCheck(checks, "error", "method", "training method is not supported.");
  }
  if (IsRunnerMethodPair(runner_profile, method)) {
    AddCheck(checks, "ok", "runner_profile", "runner_profile is supported.");
  } else {
    AddCheck(checks, "error", "runner_profile",
             "runner profile and training method are not compatible.");
  }
  if (base_model_path.empty()) {
    AddCheck(checks, "error", "base_model_path", "base_model_path is required.");
  } else {
    std::filesystem::path model_path(base_model_path);
    if (!model_path.is_absolute()) {
      AddCheck(checks, "warning", "base_model_relative_path", "base_model_path is not absolute; hostd may resolve it differently.");
    } else {
      std::error_code error;
      if (std::filesystem::exists(model_path, error) && !error) {
        AddCheck(checks, "ok", "base_model_local", "base_model_path is visible to the controller.");
      } else {
        AddCheck(checks, "info", "base_model_not_local",
                 "base_model_path is not visible to the controller; hostd will "
                 "validate it on the target node.");
      }
    }
  }
  if (dataset_source.empty()) {
    AddCheck(checks, "error", "dataset_source", "dataset_source is required.");
  } else {
    dataset_summary = InspectDatasetSample(artifacts_root, true, checks, dataset_source,
                                           dataset_format, training_config);
  }
  if (IsSupportedDatasetFormat(dataset_format)) {
    AddCheck(checks, "ok", "dataset_format", "dataset_format is directly supported by NAIM runner.");
  } else {
    AddCheck(checks, "warning", "dataset_format",
             "dataset_format will be passed to datasets.load_dataset without "
             "NAIM shape normalization.");
  }
  if (node_name.empty()) {
    AddCheck(checks, "warning", "node_name",
             "node_name is empty; the job will be stored but not assigned to "
             "hostd automatically.");
  } else {
    AddCheck(checks, "ok", "node_name", "job will be assigned to the selected node.");
  }
  if (output_root.empty()) {
    AddCheck(
        checks,
        "info",
        "output_root",
        "output_root is empty; NAIM will use " +
            (std::filesystem::path(artifacts_root) / "training-runs" / "<job-id>").string() + ".");
  } else {
    std::filesystem::path output_path(output_root);
    if (!output_path.is_absolute()) {
      AddCheck(checks, "warning", "output_relative_path", "output_root is not absolute.");
    } else {
      AddCheck(checks, "ok", "output_root", "output_root is set explicitly.");
    }
  }
  const int max_seq_length = training_config.value("max_seq_length", 0);
  if (max_seq_length < 0) {
    AddCheck(checks, "error", "max_seq_length", "max_seq_length must not be negative.");
  }
  const bool ok = std::none_of(checks.begin(), checks.end(), [](const json& check) {
    return check.value("severity", std::string{}) == "error";
  });
  const json recommended_config =
      BuildRecommendedTrainingConfig(method, dataset_format, dataset_summary, training_config, node_profile);
  return json{
      {"ok", ok},
      {"checks", checks},
      {"dataset_summary", dataset_summary},
      {"fit_profile", BuildFitProfile(method, node_profile, recommended_config)},
      {"recommended_training_config", recommended_config},
      {"recommendation_notes", BuildRecommendationNotes(method, dataset_summary, node_profile)},
      {"presets", BuildTrainingPresets()}};
}

json BuildDatasetInspection(const std::string& artifacts_root, const json& body) {
  json checks = json::array();
  const std::string dataset_source = ReadString(body, "dataset_source");
  const std::string requested_format = ReadString(body, "dataset_format");
  const std::string dataset_format =
      requested_format.empty() ? "auto" : requested_format;
  const json training_config =
      body.contains("training_config") && body.at("training_config").is_object()
          ? body.at("training_config")
          : json::object();
  json dataset_summary = json{
      {"source", dataset_source},
      {"format", dataset_format},
      {"available", false},
      {"reason", dataset_source.empty() ? "missing" : "not_checked"}};

  if (dataset_source.empty()) {
    AddCheck(checks, "error", "dataset_source", "dataset_source is required.");
  } else {
    dataset_summary = InspectDatasetSample(artifacts_root, false, checks, dataset_source,
                                           dataset_format, training_config);
  }
  const std::string detected_format =
      dataset_summary.value("detected_format", std::string{"unknown"});
  if (dataset_format != "auto" && IsSupportedDatasetFormat(dataset_format)) {
    AddCheck(checks, "ok", "dataset_format", "dataset_format was selected explicitly.");
  } else if (detected_format == "json" || detected_format == "chat_messages") {
    AddCheck(checks, "ok", "dataset_format_detected", "NAIM detected dataset_format=" + detected_format + ".");
  } else {
    AddCheck(checks, "warning", "dataset_format_unknown", "NAIM could not infer dataset_format from the sample.");
  }
  const bool ok = std::none_of(checks.begin(), checks.end(), [](const json& check) {
    return check.value("severity", std::string{}) == "error";
  });
  return json{
      {"ok", ok},
      {"checks", checks},
      {"dataset_summary", dataset_summary},
      {"recommended_dataset_format", detected_format}};
}

bool IsTrainingTextExtension(const std::filesystem::path& path) {
  const std::string ext = LowerAscii(path.extension().string());
  return ext == ".txt" || ext == ".md" || ext == ".markdown";
}

bool IsTrainingJsonExtension(const std::filesystem::path& path) {
  const std::string ext = LowerAscii(path.extension().string());
  return ext == ".json" || ext == ".jsonl";
}

std::vector<std::filesystem::path> CollectDatasetSourceFiles(
    const std::string& root, const std::filesystem::path& source) {
  std::vector<std::filesystem::path> pending{source};
  std::vector<std::filesystem::path> files;
  while (!pending.empty()) {
    const auto path = pending.back();
    pending.pop_back();
    auto entry = OpenDataset(root, path, DatasetUse::Prepare);
    if (entry.directory) {
      pending.insert(pending.end(), entry.children.begin(), entry.children.end());
    } else if (IsTrainingTextExtension(path) || IsTrainingJsonExtension(path)) {
      files.push_back(path);
    } else if (path == source) {
      throw DatasetPathError("Unsupported dataset file extension.");
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

std::vector<std::string> SplitTextIntoParagraphs(const std::string& text) {
  std::vector<std::string> paragraphs;
  std::istringstream input(text);
  std::ostringstream current;
  std::string line;
  while (std::getline(input, line)) {
    const std::string trimmed = Trim(line);
    if (trimmed.empty()) {
      const std::string paragraph = Trim(current.str());
      if (!paragraph.empty()) {
        paragraphs.push_back(paragraph);
      }
      current.str(std::string{});
      current.clear();
      continue;
    }
    if (current.tellp() > 0) {
      current << "\n";
    }
    current << trimmed;
  }
  const std::string paragraph = Trim(current.str());
  if (!paragraph.empty()) {
    paragraphs.push_back(paragraph);
  }
  return paragraphs;
}

std::string RowTextForNormalization(
    const json& row,
    const std::string& dataset_format,
    const json& training_config) {
  const std::string text_field = training_config.value("dataset_text_field", std::string{"text"});
  const std::string messages_field = training_config.value("messages_field", std::string{"messages"});
  if (row.contains(text_field) && row.at(text_field).is_string()) {
    return row.at(text_field).get<std::string>();
  }
  if ((dataset_format == "chat_messages" || dataset_format == "auto") &&
      row.contains(messages_field) &&
      row.at(messages_field).is_array()) {
    std::ostringstream text;
    for (const auto& message : row.at(messages_field)) {
      if (!message.is_object() ||
          !message.contains("content") ||
          !message.at("content").is_string()) {
        continue;
      }
      const std::string role =
          message.contains("role") && message.at("role").is_string()
              ? message.at("role").get<std::string>()
              : "user";
      if (text.tellp() > 0) {
        text << "\n";
      }
      text << role << ": " << message.at("content").get<std::string>();
    }
    return text.str();
  }
  return {};
}

json PrepareDataset(
    const std::string& artifacts_root,
    const json& body) {
  json checks = json::array();
  const std::string dataset_source = ReadString(body, "dataset_source");
  const std::string requested_format = ReadString(body, "dataset_format");
  const std::string dataset_format = requested_format.empty() ? "auto" : requested_format;
  const std::string output_name =
      body.contains("output_name") ? ReadString(body, "output_name") : GenerateTrainingJobId();
  const json training_config =
      body.contains("training_config") && body.at("training_config").is_object()
          ? body.at("training_config")
          : json::object();
  if (dataset_source.empty()) {
    AddCheck(checks, "error", "dataset_source", "dataset_source is required.");
    return json{{"ok", false}, {"checks", checks}};
  }
  if ((body.contains("output_name") && body.at("output_name") != output_name) ||
      !ValidRunId(output_name)) {
    throw DatasetPathError("Use 1 to 128 letters, digits, hyphens or underscores for output_name.");
  }
  const auto files = CollectDatasetSourceFiles(artifacts_root, dataset_source);
  if (files.empty()) {
    AddCheck(checks, "error", "dataset_no_files", "dataset_source has no supported .json/.jsonl/.txt/.md files.");
    return json{{"ok", false}, {"checks", checks}};
  }

  const std::filesystem::path output_dir =
      std::filesystem::path(artifacts_root) / "training-datasets" / output_name;
  const std::filesystem::path output_path = output_dir / "train.jsonl";
  std::size_t input_files = 0;
  std::size_t output_rows = 0;
  std::size_t skipped_rows = 0;
  PublishDataset(artifacts_root, output_name, [&](std::ostream& output) {
    for (const auto& file : files) {
      auto dataset = OpenDataset(artifacts_root, file, DatasetUse::Prepare);
      if (dataset.directory) throw DatasetPathError("Expected a dataset file.");
      auto& input = dataset.input;
      ++input_files;
      if (IsTrainingTextExtension(file)) {
        const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        for (const auto& paragraph : SplitTextIntoParagraphs(text)) {
          if (Trim(paragraph).empty()) {
            ++skipped_rows;
            continue;
          }
          output << json{{"text", paragraph}, {"source", file.string()}}.dump() << "\n";
          ++output_rows;
        }
        continue;
      }
      std::string line;
      while (std::getline(input, line)) {
        if (Trim(line).empty()) {
          continue;
        }
        const json row = json::parse(line, nullptr, false);
        if (row.is_discarded() || !row.is_object()) {
          ++skipped_rows;
          continue;
        }
        const std::string text = RowTextForNormalization(row, dataset_format, training_config);
        if (Trim(text).empty()) {
          ++skipped_rows;
          continue;
        }
        output << json{{"text", text}, {"source", file.string()}}.dump() << "\n";
        ++output_rows;
      }
    }
    return output_rows > 0;
  });
  if (output_rows == 0) {
    AddCheck(checks, "error", "dataset_prepare_empty", "dataset preparation produced no training rows.");
  } else {
    AddCheck(checks, "ok", "dataset_prepared", "dataset was normalized into JSONL text rows.");
  }
  if (skipped_rows > 0) {
    AddCheck(checks, "warning", "dataset_prepare_skipped", "some source rows could not be normalized.");
  }
  return json{
      {"ok", output_rows > 0},
      {"checks", checks},
      {"prepared_dataset",
       json{{"path", output_path.string()},
            {"format", "json"},
            {"input_files", input_files},
            {"rows", output_rows},
            {"skipped_rows", skipped_rows}}}};
}

}  // namespace

std::recursive_mutex& TrainingService::Mutex() { return training_run_mutex; }

TrainingService::TrainingService(const ControllerRequestSupport& request_support,
                                 TrainingSettings settings)
    : request_support_(request_support), settings_(settings) {}

int TrainingService::EnsureHeldControllerCheck(ControllerStore &store,
                                              const ModelTrainingJobRecord &job,
                                              const std::string &artifacts_root) {
  auto assignments = store.LoadHostAssignments(job.node_name, std::nullopt, "training:" + job.id);
  if (assignments.empty()) {
    QueueTrainingRun(store, job, artifacts_root, HostAssignmentStatus::Held);
    assignments = store.LoadHostAssignments(job.node_name, std::nullopt, "training:" + job.id);
  }
  if (assignments.size() != 1 || assignments.front().assignment_type != "model-training-run")
    throw std::runtime_error("The prepared controller check needs one target assignment.");
  return assignments.front().id;
}

json TrainingService::BuildRunPayload(
    ControllerStore &store, const ModelTrainingRunRecord &record, bool summary) const {
  auto run = json::parse(record.payload_json);
  run["kind"] = "run";
  run["owner_user_id"] = TrainingOwnership::RunOwner(run);
  if (!summary && run.contains("executors"))
    run["catalogue"] = TrainingWorkflowCatalog(run.at("executors"));
  std::size_t complete = 0;
  bool active = false, failed = false, interrupted = false;
  bool continuation_blocked = false;
  std::string phase = "Waiting for the next stage";
  int phase_priority = 0;
  auto finished_at = run.value("updated_at", std::string{});
  for (auto &stage : run["stages"]) {
    std::string status = stage.value("manual_status", "pending");
    if (!stage.value("reused", false) && !stage.at("job_ids").empty()) {
      const auto id = stage.at("job_ids").back().get<std::string>();
      stage["job_id"] = id;
      auto job = store.LoadModelTrainingJob(id);
      continuation_blocked |= !job.has_value();
      if (job) {
        ReconcileTrainingJob(store, *job);
        if (!summary) stage["job"] = BuildJobPayload(*job);
        finished_at = std::max(finished_at, job->updated_at);
        status = job->status;
        if (ActiveTrainingStatus(status)) {
          const auto host = store.LoadRegisteredHost(job->node_name);
          const auto age = host ? ControllerTimeSupport::HeartbeatAgeSeconds(host->last_heartbeat_at) : std::nullopt;
          const bool reachable = host && host->session_state == "connected" && age && *age >= -30 && *age <= 120;
          stage["connection"] = {{"state", reachable ? "connected" : "unreachable"},
                                  {"last_heartbeat_at", host ? host->last_heartbeat_at : ""},
                                  {"execution_confirmed", reachable}};
          if (!reachable)
            stage["resource_wait"] = {{"type", "worker_connection"},
                {"message", "Worker " + job->node_name + " is unreachable. Execution state is unconfirmed; restore its connection before retrying."}};
          else if (stage.contains("resource_wait") && stage["resource_wait"].value("type", "") == "worker_connection")
            stage.erase("resource_wait");
        }
        if (stage.value("confirmed", false) &&
            (status == "completed" || status == "stopped"))
          status = "completed";
        else if (stage.value("confirmation_required", false) &&
                 (status == "completed" || status == "stopped"))
          status = "awaiting_review";
      }
    }
    // A finished worker job can still fail output validation or registration.
    if (stage.value("manual_status", "pending") == "failed" &&
        !ActiveTrainingStatus(status))
      status = "failed";
    if (stage.value("manual_status", "pending") == "pending" &&
        stage.contains("budget_wait")) {
      status = "awaiting_budget";
      if (phase_priority == 0)
        phase = "Waiting for shared GPU budget";
    }
    if (stage.value("recovery_pending", false) &&
        stage.value("manual_status", "pending") == "pending" &&
        run.value("control", "running") == "running")
      status = "queued";
    if (stage.value("manual_status", "pending") == "pending" &&
        stage.contains("resource_wait") &&
        run.value("control", "running") == "running")
      status = "queued";
    if (stage.contains("release_progress") &&
        (status == "pending" || status == "queued")) {
      const auto progress = stage.at("release_progress");
      if (progress.at("completed") != progress.at("total"))
        status = run.value("control", "running") == "running" ? "running"
                                                              : "stopped";
    }
    if (stage.contains("controller_check") && !stage.contains("budget_wait") &&
        !stage.contains("resource_wait") &&
        stage.value("manual_status", std::string{}) == "pending") {
      const auto remote = stage.at("controller_check").value("state", std::string{});
      status = remote == "preparing_inputs" || remote == "prepared" ? "queued" : remote;
      if (status != "running" && status != "stopping" && status != "queued") status = "queued";
    }
    stage["status"] = status;
    continuation_blocked |= status != "completed" && status != "skipped" &&
                            status != "pending";
    if (status == "completed" || status == "skipped")
      ++complete;
    if (ActiveTrainingStatus(status)) {
      active = true;
      const int priority = status == "queued" ? 1 : 2;
      if (priority > phase_priority) {
        phase = stage.contains("resource_wait")
                    ? stage.at("resource_wait").at("message").get<std::string>()
                    : stage.at("label").get<std::string>();
        phase_priority = priority;
      }
    }
    failed = failed || status == "failed";
    interrupted = interrupted || status == "stopped";
  }
  const auto total = run["stages"].size();
  const bool stopped = run.value("control", "running") == "stopped";
  run["status"] =
      stopped ? (active ? "stopping"
                 : run.value("error_message", std::string{}).empty() ? "stopped"
                                                                     : "failed")
      : (failed || !run.value("error_message", std::string{}).empty())
          ? "failed"
      : complete == total ? "completed"
      : active            ? "running"
      : interrupted       ? "stopped"
                          : "queued";
  run["phase"] = run["status"] == "completed" ? "All stages completed" : phase;
  if (run["status"] == "completed") run["finished_at"] = finished_at;
  run["has_active_stages"] = active;
  run["completed_stages"] = complete;
  run["total_stages"] = total;
  run["can_continue"] = run.contains("graph") && stopped && !active &&
                        complete < total && !continuation_blocked;
  if (summary) {
    json result;
    for (const auto *key : {"id", "kind", "output_name", "created_at", "updated_at",
                            "status", "phase", "hidden", "completed_stages",
                            "total_stages", "has_active_stages"})
      if (run.contains(key)) result[key] = run.at(key);
    result["stages"] = json::array();
    for (const auto &stage : run.at("stages"))
      result["stages"].push_back({{"job_ids", stage.at("job_ids")},
                                  {"reused", stage.value("reused", false)}});
    return result;
  }
  if (run.value("execution_contract_version", 0) == 2) {
    TrainingBudgetLedger ledger(store.db_path());
    run["budget"] =
        ledger.RunUsage(run.at("id"), run.at("budget").at("limit_hours"));
    run["experiment_budget"] = ledger.Read(run.at("experiment_budget_id"));
  }
  return run;
}

ServiceResult TrainingService::ListRuns(const TrainingCaller& caller,
                                        const std::string& db_path,
                                        const std::map<std::string, std::string>& query) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::Read))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    ControllerStore store(db_path);
    const auto view = query.find("view");
    const bool summary = view != query.end() && view->second == "summary";
    json runs = json::array();
    std::set<std::string> members;
    const auto records = summary ? store.LoadModelTrainingRunSummaries()
                                 : store.LoadModelTrainingRuns();
    for (const auto &record : records) {
      auto run = BuildRunPayload(store, record, summary);
      for (const auto &stage : run["stages"]) {
        if (!stage.value("reused", false))
          for (const auto &id : stage["job_ids"])
            members.insert(id.get<std::string>());
      }
      if (summary) run.erase("stages");
      if (!run.value("hidden", false))
        runs.push_back(std::move(run));
    }
    // Existing independent jobs are one-stage history entries. The jobs API
    // remains the artifact/source catalogue and execution interface.
    for (auto job : store.LoadModelTrainingJobs()) {
      if (job.hidden || members.contains(job.id))
        continue;
      ReconcileTrainingJob(store, job);
      auto item = BuildJobPayload(job, summary);
      item["kind"] = "job";
      item["owner_user_id"] = store.LoadModelTrainingJobOwner(job.id);
      runs.push_back(std::move(item));
    }
    std::sort(runs.begin(), runs.end(), [](const json &a, const json &b) {
      return a.at("created_at").get<std::string>() >
             b.at("created_at").get<std::string>();
    });
    return Result(ServiceOutcome::Ok, json{{"runs", runs}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::CreateRun(const TrainingCaller& caller,
                                         const std::string& db_path,
                                         const json& body) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    ControllerStore store(db_path);
    const TrainingOwnership ownership(store, caller);
    if (auto refused = ownership.RefuseStageJobs(body))
      return *refused;
    const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
    auto id = ReadString(body, "id");
    if (id.empty())
      id = GenerateTrainingJobId();
    if (!ValidRunId(id) || ReadString(body, "output_name").empty() ||
        !body.contains("stages") || !body.at("stages").is_array() ||
        body.at("stages").empty() || body.at("stages").size() > 100)
      return Result(ServiceOutcome::Unprocessable, json{{"message",
                     "provide a valid run ID, name and 1 to 100 stages"}});
    if (store.LoadModelTrainingRun(id) || store.LoadModelTrainingJob(id))
      return Result(ServiceOutcome::Conflict, json{{"message", "run ID already exists"}});
    json stages = json::array();
    std::string started_at = now;
    std::set<std::string> keys, jobs;
    for (const auto &source : body.at("stages")) {
      const auto key = ReadString(source, "key"),
                 label = ReadString(source, "label");
      if (!ValidRunId(key) || label.empty() || !keys.insert(key).second)
        return Result(ServiceOutcome::Unprocessable,
                         json{{"message", "stage keys must be distinct and "
                                          "labels must not be empty"}});
      const bool reused = source.value("reused", false);
      auto ids = source.value("job_ids", json::array());
      if (!ids.is_array() || ids.size() > 100)
        return Result(ServiceOutcome::Unprocessable, json{{"message", "invalid stage job list"}});
      for (const auto &item : ids) {
        if (!item.is_string() || !ValidRunId(item.get<std::string>()) ||
            !jobs.insert(item.get<std::string>()).second)
          return Result(ServiceOutcome::Unprocessable,
              json{{"message", "stage job IDs must be valid and distinct"}});
        if (!reused && TrainingOwnership::OwningRun(store, item.get<std::string>()))
          return Result(ServiceOutcome::Conflict, json{{"message", "a job can belong to only one run"}});
        if (!reused) {
          const auto job =
              store.LoadModelTrainingJob(item.get<std::string>());
          if (job && !job->created_at.empty())
            started_at = std::min(started_at, job->created_at);
        }
        if (reused) {
          auto job = store.LoadModelTrainingJob(item.get<std::string>());
          if (job)
            ReconcileTrainingJob(store, *job);
          if (!job || job->status != "completed")
            return Result(ServiceOutcome::Conflict, json{{"message", "only completed jobs can be reused"}});
        }
      }
      if (reused && ids.empty())
        return Result(ServiceOutcome::Unprocessable,
            json{{"message", "a reused stage requires a completed job"}});
      stages.push_back(json{{"key", key},
                            {"label", label},
                            {"job_ids", ids},
                            {"reused", reused},
                            {"manual", source.value("manual", false)},
                            {"manual_status", "pending"},
                            {"confirmation_required",
                             source.value("confirmation_required", false)},
                            {"confirmed", false}});
    }
    json run{{"id", id},
             {"output_name", ReadString(body, "output_name")},
             {"control", "running"},
             {"stages", stages},
             {"created_at", started_at},
             {"registered_at", now},
             {"registered_by_user_id", ownership.CallerUserId()},
             {"updated_at", now},
             {"hidden", false}};
    ModelTrainingRunRecord record{id, run.dump()};
    store.UpsertModelTrainingRun(record);
    return Result(ServiceOutcome::Created, json{{"run", BuildRunPayload(store, record)}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::ReadRun(const TrainingCaller& caller,
                                       const std::string& db_path,
                                       const std::string& id) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::Read))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    ControllerStore store(db_path);
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, json{{"message", "training run not found"}});
    return Result(ServiceOutcome::Ok, json{{"run", BuildRunPayload(store, *record)}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::FindRun(const TrainingCaller& caller,
                                       const std::string& db_path,
                                       TrainingAccess::Need need,
                                       const std::string& id) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, need))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  ControllerStore store(db_path);
  const auto record = store.LoadModelTrainingRun(id);
  if (!record)
    return Result(ServiceOutcome::NotFound, json{{"message", "training run not found"}});
  if (need != TrainingAccess::Need::Read)
    if (auto refused = TrainingOwnership(store, caller).RefuseRun(json::parse(record->payload_json)))
      return *refused;
  return Result(ServiceOutcome::Ok, json::object());
}

ServiceResult TrainingService::RenameRun(const TrainingCaller& caller,
                                         const std::string& db_path,
                                         const std::string& id,
                                         const json& body) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    ControllerStore store(db_path);
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, json{{"message", "training run not found"}});
    auto run = json::parse(record->payload_json);
    if (auto refused = TrainingOwnership(store, caller).RefuseRun(run))
      return *refused;
    // This also updates the state of the active jobs of the run.
    BuildRunPayload(store, *record);
    const auto name = ReadString(body, "output_name");
    if (name.empty())
      return Result(ServiceOutcome::Unprocessable, json{{"message", "run name is required"}});
    run["output_name"] = name;
    return SaveRun(store, *record, run);
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::UpdateRunStage(const TrainingCaller& caller,
                                              const std::string& db_path,
                                              const std::string& id,
                                              const std::string& key,
                                              const json& body) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    ControllerStore store(db_path);
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, json{{"message", "training run not found"}});
    auto run = json::parse(record->payload_json);
    const TrainingOwnership ownership(store, caller);
    if (auto refused = ownership.RefuseRun(run))
      return *refused;
    if (auto refused = ownership.RefuseStageJobs(body))
      return *refused;
    // This also updates the state of the active jobs of the run.
    BuildRunPayload(store, *record);
    auto it = std::find_if(
        run["stages"].begin(), run["stages"].end(),
        [&](const json &stage) { return stage.at("key") == key; });
    if (it == run["stages"].end())
      return Result(ServiceOutcome::NotFound, json{{"message", "stage not found"}});
    auto &stage = *it;
    if (run.contains("graph"))
      return Result(ServiceOutcome::Conflict, {{"message", "Graph actions use recorded execution results. Use the workflow and action recovery controls."}});
    if (body.contains("job_id")) {
      const auto job_id = ReadString(body, "job_id");
      if (!ValidRunId(job_id) || stage.value("reused", false))
        return Result(ServiceOutcome::Unprocessable, json{{"message", "invalid stage job ID"}});
      if (std::find(stage["job_ids"].begin(), stage["job_ids"].end(),
                    job_id) == stage["job_ids"].end()) {
        if (stage["job_ids"].size() >= 100 || TrainingOwnership::OwningRun(store, job_id))
          return Result(ServiceOutcome::Conflict,
                           json{{"message", "job is already assigned or the "
                                            "attempt limit was reached"}});
        if (!stage["job_ids"].empty()) {
          auto previous = store.LoadModelTrainingJob(
              stage["job_ids"].back().get<std::string>());
          if (!previous)
            return Result(ServiceOutcome::Conflict,
                json{{"message",
                      "submit the planned attempt before adding another"}});
          ReconcileTrainingJob(store, *previous);
          if (ActiveTrainingStatus(previous->status) ||
              previous->status == "completed")
            return Result(ServiceOutcome::Conflict,
                json{
                    {"message",
                     "only failed or stopped stages can get a new attempt"}});
        }
        stage["job_ids"].push_back(job_id);
        stage["confirmed"] = false;
      }
    }
    if (body.contains("status")) {
      const auto status = ReadString(body, "status");
      if (stage.value("manual", false) && stage["job_ids"].empty()) {
        if (status != "pending" && status != "running" &&
            status != "completed" && status != "failed" &&
            status != "skipped" && status != "stopped")
          return Result(ServiceOutcome::Unprocessable,
                           json{{"message", "invalid manual stage status"}});
        if (status == "running" &&
            run.value("control", "running") != "running")
          return Result(ServiceOutcome::Conflict,
              json{{"message", "resume the run before starting a stage"}});
        stage["manual_status"] = status;
        if (body.contains("result"))
          stage["result"] = body.at("result");
      } else {
        if (status != "completed" || stage["job_ids"].empty())
          return Result(ServiceOutcome::Unprocessable, json{{"message",
                         "job stages can only confirm a finished job"}});
        auto job = store.LoadModelTrainingJob(
            stage["job_ids"].back().get<std::string>());
        if (job)
          ReconcileTrainingJob(store, *job);
        if (!job || (job->status != "completed" && job->status != "stopped"))
          return Result(ServiceOutcome::Conflict, json{{"message", "stage is still active or failed"}});
        stage["confirmed"] = true;
      }
    }
    return SaveRun(store, *record, run);
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::ControlRun(const TrainingCaller& caller,
                                          const std::string& db_path,
                                          const std::string& id,
                                          const std::string& action,
                                          const json& body) const {
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    if (action != "stop" && action != "resume" && action != "hide" && action != "fail")
      throw std::invalid_argument("unknown training run action");
    ControllerStore store(db_path);
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, json{{"message", "training run not found"}});
    const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
    auto run = json::parse(record->payload_json);
    if (auto refused = TrainingOwnership(store, caller).RefuseRun(run))
      return *refused;
    auto current = BuildRunPayload(store, *record);
    const auto status = current.at("status").get<std::string>();
    if (action == "hide") {
      if (ActiveTrainingStatus(status) ||
          current.value("has_active_stages", false))
        return Result(ServiceOutcome::Conflict,
                         json{{"message", "stop the run before hiding it"}});
      run["hidden"] = true;
    } else {
      if (action == "resume" && status != "stopped" && status != "failed")
        return Result(ServiceOutcome::Conflict, json{{"message", "only stopped or failed runs can resume"}});
      if (action == "stop" && !ActiveTrainingStatus(status) &&
          !current.value("has_active_stages", false) && status != "stopped")
        return Result(ServiceOutcome::Conflict, json{{"message", "run is not active"}});
      if (action == "resume" && run.contains("graph")) {
        if (!current.value("can_continue", false))
          return Result(ServiceOutcome::Conflict,
                           json{{"message", "Select the interrupted action "
                                            "and choose its recovery first."}});
        run["workflow_finished"] = false;
      }
      run["control"] = action == "resume" ? "running" : "stopped";
      run["error_message"] =
          action == "fail"
              ? ReadString(body, "message")
              : "";
      if (action == "fail" && run["error_message"].get<std::string>().empty())
        return Result(ServiceOutcome::Unprocessable, json{{"message", "provide the stage failure reason"}});
      // Save the latch first. A retry also repairs a partial control request.
      run["updated_at"] = now;
      store.UpsertModelTrainingRun({id, run.dump()});
      for (auto &stage : run["stages"]) {
        if (stage.contains("cleanup_plan_id") && action != "resume" && stage.value("manual_status", std::string{}) != "completed") {
          stage["cleanup_progress"] = naim::controller::TrainingArtifactCleanup(store).Cancel(stage.at("cleanup_plan_id"));
          stage["manual_status"] = "stopped";
        }
        if (stage.contains("controller_check_spec") && action != "resume" &&
            stage.value("manual_status", std::string{}) != "completed") {
          const auto remote = naim::controller::TrainingControllerChecks(db_path, "")
                                  .Cancel(stage.at("controller_check_spec"));
          stage["controller_check"] = remote;
          if (remote.at("state") == "stopped") stage["manual_status"] = "stopped";
        }
        if (stage.contains("workspace_releases") &&
            stage.value("manual_status", std::string{}) != "completed") {
          if (action == "resume") {
            stage["attempt"] = stage.value("attempt", 0) + 1;
            stage["manual_status"] = "pending";
            stage.erase("error_message");
          } else {
            for (const auto &plan : stage.at("workspace_releases"))
              for (const auto &assignment : store.LoadHostAssignments(
                       plan.at("node_name").get<std::string>(), std::nullopt,
                       "training-release:" + id + ":" +
                           plan.at("job_id").get<std::string>()))
                if (assignment.status == HostAssignmentStatus::Pending ||
                    assignment.status == HostAssignmentStatus::Claimed)
                  store.UpdateHostAssignmentStatus(
                      assignment.id, HostAssignmentStatus::Superseded,
                      "Workspace release stopped with its owning workflow");
          }
        }
        if (stage.value("manual", false) && stage["job_ids"].empty()) {
          // An external executor must acknowledge stop after its work exits.
          if (action == "resume" &&
                   stage.value("manual_status", "pending") == "stopped")
            stage["manual_status"] = "pending";
        }
      }
      for (const auto &stage : current["stages"]) {
        if (stage.value("reused", false) || !stage.contains("job") ||
            stage.at("status") == "completed")
          continue;
        const auto child = stage.at("job");
        const auto state = child.at("status").get<std::string>();
        if (((action == "stop" || action == "fail") &&
             ActiveTrainingStatus(state)) ||
            (action == "resume" &&
             (state == "stopped" || state == "failed"))) {
          const auto response =
              UpdateJobStatus(TrainingCaller::Component("training.runs"), db_path,
                              child.at("id").get<std::string>(),
                              action == "resume" ? "queued" : "stopping",
                              action == "resume" ? "queued" : "stopping");
          if (response.outcome != ServiceOutcome::Ok)
            return response;
        }
      }
    }
    return SaveRun(store, *record, run);
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::SaveRun(ControllerStore& store,
                                       ModelTrainingRunRecord& record,
                                       json& run) const {
  run["updated_at"] = ControllerTimeSupport::UtcNowSqlTimestamp();
  record.payload_json = run.dump();
  store.UpsertModelTrainingRun(record);
  return Result(ServiceOutcome::Ok, json{{"run", BuildRunPayload(store, record)}});
}

void TrainingService::EnsureWorkflowAssignment(
    ControllerStore &store, const ModelTrainingJobRecord &job,
    const std::string &artifacts_root) {
  if (!LatestTrainingAssignment(store, job.node_name, job.id))
    QueueTrainingRun(store, job, artifacts_root, HostAssignmentStatus::Pending,
                     true);
}

json TrainingService::BuildJobPayload(const ModelTrainingJobRecord& job, bool summary) const {
  if (summary) {
    json result = {{"id", job.id}, {"status", job.status}, {"phase", job.phase},
                   {"method", job.method}, {"node_name", job.node_name},
                   {"output_name", job.output_name}, {"created_at", job.created_at},
                   {"updated_at", job.updated_at}};
    if (job.method == "ctc_cache") {
      const auto config = json::parse(job.training_config_json, nullptr, false);
      if (config.is_object())
        result["training_config"] = {{"audio_feature_layer", config.value("audio_feature_layer", "projected")}};
    }
    return result;
  }
  json config = json::parse(job.training_config_json, nullptr, false);
  if (config.is_discarded()) {
    config = json::object();
  }
  config.erase("executor_credential_envelope");
  return json{
      {"id", job.id},
      {"status", job.status},
      {"phase", job.phase},
      {"method", job.method},
      {"runner_profile", job.runner_profile},
      {"model_id", job.model_id},
      {"base_model_path", job.base_model_path},
      {"dataset_source", job.dataset_source},
      {"dataset_format", job.dataset_format},
      {"node_name", job.node_name},
      {"output_root", job.output_root},
      {"output_name", job.output_name},
      {"adapter_artifact_path", job.adapter_artifact_path},
      {"progress_store_path", job.progress_store_path},
      {"training_config", config},
      {"error_message", job.error_message},
      {"hidden", job.hidden},
      {"created_at", job.created_at},
      {"updated_at", job.updated_at},
  };
}

ServiceResult TrainingService::Result(ServiceOutcome outcome, json payload) {
  return ServiceResult{outcome, std::move(payload)};
}

std::optional<ServiceResult> TrainingService::RejectControllerCheckChange(
    const std::string& job_id) {
  if (!job_id.starts_with("rc-"))
    return std::nullopt;
  return Result(ServiceOutcome::Conflict,
                {{"message", "Control this controller check from its source training graph."}});
}

std::string TrainingService::FailureMessage(const ServiceResult& result,
                                            const std::string& fallback) {
  const auto message = result.payload.value("message", fallback);
  if (result.outcome != ServiceOutcome::InternalError) {
    return message;
  }
  std::cerr << "training operation internal error message=" << message.substr(0, 512) << '\n';
  return "Internal Server Error";
}

ServiceResult TrainingService::ReadInspection(const TrainingCaller& caller,
                                              const std::string& db_path,
                                              const std::string& inspection_id) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  try {
    ControllerStore store(db_path);
    if (auto denied = TrainingAccess::Check(store, caller, TrainingAccess::Need::Read))
      return *denied;
    if (inspection_id.empty() ||
        !std::all_of(inspection_id.begin(), inspection_id.end(),
                     [](unsigned char ch) { return std::isdigit(ch); }))
      return Result(ServiceOutcome::InvalidRequest, json{{"message", "invalid inspection id"}});
    const auto assignment = store.LoadHostAssignment(std::stoi(inspection_id));
    if (!assignment.has_value() || assignment->assignment_type != "model-training-inspect")
      return Result(ServiceOutcome::NotFound, json{{"message", "inspection not found"}});
    const auto progress = json::parse(assignment->progress_json, nullptr, false);
    return Result(ServiceOutcome::Ok,
                  json{{"status", ToString(assignment->status)},
                       {"message", assignment->status_message},
                       {"inspection", progress.is_object() && progress.contains("report")
                                          ? progress.at("report").value("inspection", json::object())
                                          : json::object()}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"message", error.what()}});
  }
}

ServiceResult TrainingService::ListPresets(const TrainingCaller& caller,
                                           const std::string& db_path) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::Read))
    return *denied;
  auto presets = BuildTrainingPresets();
  presets.push_back(json{{"id", "embeddinggemma2_contextual_reader"},
      {"label", "EmbeddingGemma 2: contextual word reader"},
      {"description", "Train a contextual reader on frozen pre-projection audio features."},
      {"method", "ctc_head"}, {"runner_profile", "hf-audio-ctc"}, {"dataset_format", "speech_jsonl"},
      {"training_config", json{{"decoder", "word_embeddings"}, {"audio_feature_layer", "last_audio_layer"},
          {"reader_layers", 12}, {"reader_hidden_size", 768}, {"reader_attention_heads", 12},
          {"reader_intermediate_size", 3072}, {"reader_position_kernel", 15},
          {"learning_rate", 0.0003}, {"warmup_steps", 0.03}, {"save_steps", 500},
          {"logging_steps", 20}, {"per_device_train_batch_size", 2}, {"gradient_accumulation_steps", 4},
          {"num_train_epochs", 20}, {"max_runtime_seconds", 8100}, {"seed", 42}}}});
  for (const std::string decoder : {"subword", "word_embeddings"}) {
    presets.push_back(json{
        {"id", "ctc_" + decoder},
        {"label", "Speech CTC: " + decoder},
        {"description",
         "Train a CTC reader with a frozen EmbeddingGemma 2 audio encoder."},
        {"method", "ctc_head"},
        {"runner_profile", "hf-audio-ctc"},
        {"dataset_format", "speech_jsonl"},
        {"training_config", json{{"decoder", decoder},
                                 {"learning_rate", 0.001},
                                 {"per_device_train_batch_size", 2},
                                 {"gradient_accumulation_steps", 4},
                                 {"num_train_epochs", 10},
                                 {"logging_steps", 10},
                                 {"save_steps", 100},
                                 {"save_total_limit", 2},
                                 {"seed", 42},
                                 {"max_runtime_seconds", 3600}}}});
  }
  return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"presets", presets}});
}

ServiceResult TrainingService::PreflightJob(const TrainingCaller& caller,
                                           const std::string& db_path,
                                           const std::string& artifacts_root,
                                           const json& body) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  try {
    const json preflight = BuildTrainingPreflight(artifacts_root, body);
    return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"preflight", preflight}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"status", "bad_request"}, {"message", error.what()}});
  }
}

ServiceResult TrainingService::InspectDataset(const TrainingCaller& caller,
                                             const std::string& db_path,
                                             const std::string& artifacts_root,
                                             const json& body) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  try {
    const auto node = ReadString(body, "node_name");
    if (!node.empty()) {
      if (auto denied = CheckRuntimeOverrides(caller, db_path, body, false)) return *denied;
      if (ReadString(body, "dataset_source").empty()) return Result(ServiceOutcome::Unprocessable, json{{"message", "dataset_source is required"}});
      ControllerStore store(db_path);
      HostAssignment assignment;
      assignment.node_name = node;
      assignment.plane_name = "training-inspection:" + GenerateTrainingJobId();
      assignment.desired_generation = 1;
      assignment.assignment_type = "model-training-inspect";
      assignment.desired_state_json = body.dump();
      store.EnqueueHostAssignments({assignment}, "inspect training dataset");
      const auto saved = store.LoadHostAssignments(node, std::nullopt, assignment.plane_name);
      return Result(ServiceOutcome::Accepted, json{{"status", "queued"}, {"inspection_assignment_id", saved.back().id}});
    }
    const json inspection = BuildDatasetInspection(artifacts_root, body);
    return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"inspection", inspection}});
  } catch (const DatasetPathError& error) {
    return Result(ServiceOutcome::Unprocessable,
                  json{{"status", "validation_error"}, {"message", error.what()}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"status", "bad_request"}, {"message", error.what()}});
  }
}

ServiceResult TrainingService::PrepareDatasetRequest(const TrainingCaller& caller,
                                                    const std::string& db_path,
                                                    const std::string& artifacts_root,
                                                    const json& body) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  try {
    const json prepared = PrepareDataset(artifacts_root, body);
    return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"preparation", prepared}});
  } catch (const DatasetPathError& error) {
    return Result(ServiceOutcome::Unprocessable,
                  json{{"status", "validation_error"}, {"message", error.what()}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InvalidRequest, json{{"status", "bad_request"}, {"message", error.what()}});
  }
}

ServiceResult TrainingService::CreateJob(const TrainingCaller& caller,
                                        const std::string& db_path,
                                        const std::string& artifacts_root,
                                        const json& body,
                                        HostAssignmentStatus initial_status) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  try {
    {
      ControllerStore store(db_path);
      if (auto refused = TrainingOwnership(store, caller).RefuseNewJob(body))
        return *refused;
    }
    ModelTrainingJobRecord job;
    job.id = ReadString(body, "id");
    if (job.id.empty()) {
      job.id = GenerateTrainingJobId();
    }
    if (job.id.size() > 128 || !std::all_of(job.id.begin(), job.id.end(), [](unsigned char ch) {
          return std::isalnum(ch) || ch == '-' || ch == '_';
        })) return Result(ServiceOutcome::Unprocessable, json{{"message", "training id must use letters, digits, hyphens or underscores"}});
    if (job.id.starts_with("rc-") && initial_status != HostAssignmentStatus::Held)
      return Result(ServiceOutcome::Unprocessable, {{"message", "This identifier is reserved for approved controller checks."}});
    job.method = ReadString(body, "method");
    if (job.method.empty()) {
      job.method = "sft_lora";
    }
    job.runner_profile = ReadString(body, "runner_profile");
    if (job.runner_profile.empty()) {
      job.runner_profile = "hf-trl-sft";
    }
    job.model_id = ReadString(body, "model_id");
    job.base_model_path = ReadString(body, "base_model_path");
    job.dataset_source = ReadString(body, "dataset_source");
    job.dataset_format = ReadString(body, "dataset_format");
    if (job.dataset_format.empty()) {
      job.dataset_format = "chat_messages";
    }
    job.node_name = ReadString(body, "node_name");
    job.output_name = ReadString(body, "output_name");
    if (job.output_name.empty()) {
      job.output_name = job.id;
    }
    job.output_root = ReadString(body, "output_root");
    if (job.output_root.empty()) {
      job.output_root = (std::filesystem::path(artifacts_root) / "training-runs" / job.id).string();
    }
    job.adapter_artifact_path =
        (std::filesystem::path(job.output_root) / "adapter").string();
    job.progress_store_path =
        (std::filesystem::path(job.output_root) / "progress.rocksdb").string();
    if (auto denied = CheckRuntimeOverrides(caller, db_path, body,
                                            job.runner_profile == "naim-executor")) {
      return *denied;
    }
    job.training_config_json =
        body.contains("training_config") && body.at("training_config").is_object()
            ? body.at("training_config").dump()
            : json::object().dump();
    job.created_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    job.updated_at = job.created_at;

    if (!IsAllowedMethod(job.method)) {
      return Result(ServiceOutcome::Unprocessable,
          json{{"status", "validation_error"},
               {"message", "training method is not supported"}});
    }
    if (!IsRunnerMethodPair(job.runner_profile, job.method)) {
      return Result(ServiceOutcome::Unprocessable,
          json{{"status", "validation_error"},
               {"message",
                     "runner profile and training method are not compatible"}});
    }
    if (job.base_model_path.empty()) {
      return Result(ServiceOutcome::Unprocessable,
          json{{"status", "validation_error"}, {"message", "base_model_path is required"}});
    }
    if (job.dataset_source.empty()) {
      return Result(ServiceOutcome::Unprocessable,
          json{{"status", "validation_error"}, {"message", "dataset_source is required"}});
    }

    auto configuration = json::parse(job.training_config_json);
    // Only the workflow resolves remote inputs. Never accept this flag from a request.
    configuration.erase("controller_workflow_inputs");
    configuration.erase("training_gpu_backend");
    configuration.erase("lora_group");
    configuration.erase("training_group");
    configuration.erase("training_group_requested_seconds");
    if (caller.component() != "training.workflow") {
      configuration.erase("lora_peer_gpu_lease_id");
      configuration.erase("training_group_lease_ids");
      configuration.erase("training_resume_job_id");
      configuration.erase("training_resume_step");
    }
    const auto placement = ReadTrainingPlacement(configuration);
    if (placement) {
      if (initial_status != HostAssignmentStatus::Pending ||
          configuration.value("dry_run", false) ||
          configuration.value("input_preparation", false) ||
          !std::filesystem::path(job.base_model_path).is_absolute() ||
          !std::filesystem::path(job.dataset_source).is_absolute())
        throw std::invalid_argument("Use a live GPU job with verified local inputs for training groups.");
      if (job.method != "sft_lora" && job.method != "sft_qlora" &&
          job.method != "ctc_head" && job.method != "ctc_lora" &&
          job.method != "punctuation_head" && job.method != "executor_run")
        throw std::invalid_argument("Select a training method for the worker group.");
      if (configuration.contains("resume_from_checkpoint") &&
          configuration.at("resume_from_checkpoint") != false &&
          configuration.at("resume_from_checkpoint") != nullptr &&
          !configuration.contains("training_resume_job_id"))
        throw std::invalid_argument("Use the group recovery action to continue from a retained checkpoint.");
      job.node_name = placement->workers.front().node_name;
      configuration["gpu_ids"] = placement->workers.front().gpu_ids;
      if (job.runner_profile != "naim-executor")
        configuration.erase("training_image");
    }
    ValidateLoraPair(configuration, job.node_name, job.method);
    if (!LoraPeer(configuration).empty())
      configuration.erase("training_image");
    if (initial_status != HostAssignmentStatus::Held) {
      configuration.erase("controller_budget_source");
      configuration.erase("controller_source_request");
      configuration.erase("controller_check_spec_sha256");
    }
    job.training_config_json = configuration.dump();

    if (job.runner_profile != "naim-executor" &&
        (configuration.contains("native_source") ||
         configuration.contains("executor_files") ||
         configuration.value("storage_publication", json::object())
                 .value("format", std::string{}) == "files-v2"))
      return Result(ServiceOutcome::Unprocessable,
                       {{"message", "Use a registered executor for checked "
                                    "native sources and artifact files."}});
    if (job.runner_profile == "naim-executor") {
      ControllerStore registry(db_path);
      auto allowed = TrainingExecutors(registry);
      std::string block_id;
      if (const auto owner = TrainingOwnership::OwningRun(registry, job.id, &block_id))
        allowed = TrainingStageExecutors(json::parse(owner->payload_json), block_id);
      const auto &manifest = configuration.at("executor_manifest");
      const auto found = std::find(allowed.begin(), allowed.end(), manifest);
      if (found == allowed.end())
        return Result(ServiceOutcome::Unprocessable, {{"message", "Select a registered immutable executor."}});
      const auto binding = TrainingExecutorOperation(allowed, "runtime." + manifest.at("id").get<std::string>() + "." + configuration.at("executor_operation").get<std::string>());
      configuration["executor_parameters"] = TrainingExecutorParameters(
          binding.at("operation"), configuration.at("executor_parameters"));
      const bool training = binding.at("operation").value("category", std::string{}) == "train";
      if (placement && (!training ||
                        !binding.at("operation").at("resources").value("training_group", false)))
        throw std::invalid_argument("Select a training operation that supports the chosen group mode.");
      configuration["completion_policy"] = training ? "training_limit" : "until_result";
      if (!training)
        configuration.erase("max_runtime_seconds");
      configuration.erase("executor_credential_envelope");
      if (const auto sealed = ResolveTrainingCredential(
              registry, job.node_name, binding.at("operation"),
              configuration.at("executor_parameters"));
          !sealed.is_null())
        configuration["executor_credential_envelope"] = sealed;
      const auto host = registry.LoadRegisteredHost(job.node_name);
      if (!host) return Result(ServiceOutcome::Unprocessable, {{"message", "Select a registered executor node."}});
      const auto capabilities = json::parse(host->capabilities_json);
      if (capabilities.value("runtime_capabilities", json::object()).value("training_executor", 0) < 1)
        return Result(ServiceOutcome::Unprocessable, {{"message", "Update this node's worker to support registered Training executors."}});
      if ((configuration.value("storage_publication", json::object()).value("format", std::string{}) == "files-v2" ||
           !configuration.value("executor_files", json::array()).empty()) &&
          capabilities.value("runtime_capabilities", json::object()).value("training_artifact_files", 0) != 1)
        return Result(ServiceOutcome::Unprocessable, {{"message", "Update this worker to transfer checked artifact files."}});
      configuration.erase("native_source");
      if (binding.at("operation").contains("native_source_parameter")) {
        if (capabilities.value("runtime_capabilities", json::object())
                .value("training_artifact_files", 0) != 1)
          return Result(ServiceOutcome::Unprocessable,
              {{"message",
                "Update this worker to prepare checked native source views."}});
        const auto key = binding.at("operation")
                             .at("native_source_parameter")
                             .get<std::string>();
        configuration["native_source"] = ResolveTrainingNativeArtifactSource(
            registry, configuration.at("executor_parameters").at(key),
            job.node_name);
      }
      if (configuration.value("storage_publication", json::object())
              .value("format", std::string{}) == "files-v2") {
        auto &publication = configuration["storage_publication"];
        publication["existing_versions"] = json::array();
        for (const auto &version : TrainingArtifacts(registry).List())
          for (const auto &copy : version.at("replicas")) {
            const auto saved =
                copy.value("storage_publication", json::object());
            if (copy.value("state", std::string{}) == "ready" &&
                saved.value("type", std::string{}) == "files-v2" &&
                saved.value("status", std::string{}) == "verified" &&
                saved.at("node_name") == publication.at("node_name")) {
              publication["existing_versions"].push_back(version.at("sha256"));
              break;
            }
          }
      }
      configuration["min_free_disk_bytes"] = binding.at("operation").at("resources").at("min_disk_mb").get<std::uint64_t>() * 1024 * 1024;
      configuration["min_free_gpu_mib"] = binding.at("operation").at("resources").at("min_gpu_memory_mb");
      configuration["min_free_host_mib"] = binding.at("operation").at("resources").at("min_host_memory_mb");
      const auto storage_root = capabilities.value("storage_root", capabilities.value("capacity_summary", json::object()).value("storage_root", std::string{}));
      configuration["executor_mounts"] = TrainingExecutorMounts(binding.at("operation"), configuration.at("executor_parameters"), storage_root);
      job.training_config_json = configuration.dump();
      const bool gpu = binding.at("operation").at("resources").at("gpu");
      if ((job.method == "executor_run") != gpu || configuration.at("training_image") != manifest.at("image"))
        return Result(ServiceOutcome::Unprocessable, {{"message", "The job must use its executor image and declared resources."}});
    }
    if (job.method != "dataset_prepare" && !configuration.value("dry_run", false) && !job.node_name.empty() &&
        (!configuration.contains("gpu_ids") ||
         !configuration.at("gpu_ids").is_array() ||
         configuration.at("gpu_ids").empty())) {
      return Result(ServiceOutcome::Unprocessable, json{{"status", "validation_error"},
                    {"message", "select explicit gpu_ids for real training"}});
    }
    if (job.runner_profile == "hf-audio-ctc" &&
        job.dataset_format != "speech_jsonl") {
      return Result(ServiceOutcome::Unprocessable, json{{"message", "speech training requires speech_jsonl"}});
    }
    ControllerStore duplicate_store(db_path);
    const auto lora_peer = LoraPeer(configuration);
    if (placement)
      for (const auto &worker : placement->workers) {
        const auto caps = TrainingWorkerCapabilities(duplicate_store, worker.node_name, TrainingPlacementNeedsTls(*placement));
        (void)TrainingWorkerRoot(caps);
        const auto runtime = caps.at("runtime_capabilities");
        if (job.runner_profile == "naim-executor" &&
            (runtime.value("training_executor", 0) != 1 ||
             runtime.value("training_artifact_files", 0) != 1))
          throw std::invalid_argument("Update every worker to run checked Training executors.");
      }
    if (!lora_peer.empty()) {
      if (initial_status != HostAssignmentStatus::Pending ||
          !std::filesystem::path(job.base_model_path).is_absolute() ||
          !std::filesystem::path(job.dataset_source).is_absolute() ||
          configuration.value("input_preparation", false) ||
          configuration.contains("executor_inputs"))
        throw std::invalid_argument(
            "Use identical prepared model and dataset paths on both LoRA workers.");
      (void)LoraHostCapabilities(duplicate_store, job.node_name);
      (void)LoraPeerWorkspace(duplicate_store, lora_peer, job.id);
    }
    const auto run = TrainingOwnership::OwningRun(duplicate_store, job.id);
    if (run) {
      const auto parent = json::parse(run->payload_json);
      if (parent.value("control", "running") != "running" ||
          parent.value("hidden", false))
        return Result(ServiceOutcome::Conflict, json{{"message",
                       "resume the training run before submitting a stage"}});
      if (placement && parent.value("execution_contract_version", 0) != 2)
        throw std::invalid_argument("Start a new workflow to reserve every training worker.");
      if (parent.value("execution_contract_version", 0) == 2 &&
          !configuration.value("dry_run", false) &&
          !configuration.value("gpu_ids", json::array()).empty()) {
        if (!configuration.contains("gpu_lease_id"))
          return Result(ServiceOutcome::Conflict, {{"message", "Reserve the shared GPU allowance "
                                             "before submitting this block."}});
        const auto lease = TrainingBudgetLedger(db_path).Lease(
            configuration.at("gpu_lease_id"));
        if (lease.at("state") != "queued" || lease.at("job_id") != job.id ||
            lease.at("run_id") != parent.at("id") ||
            lease.at("node_name") != job.node_name ||
            lease.at("gpu_count") != configuration.at("gpu_ids").size() ||
            lease.at("budget_id") != parent.at("experiment_budget_id") ||
            configuration.value("experiment_budget_id", std::string{}) !=
                parent.at("experiment_budget_id").get<std::string>())
          return Result(ServiceOutcome::Conflict, {{"message",
                     "The GPU reservation does not match this graph block."}});
        if (placement) {
          const auto ids = configuration.value("training_group_lease_ids", json::array());
          if (!ids.is_array() || ids.size() != placement->workers.size() ||
              ids.front() != configuration.at("gpu_lease_id"))
            throw std::invalid_argument("Reserve GPU time for each training worker.");
          TrainingBudgetLedger ledger(db_path);
          for (std::size_t index = 0; index < placement->workers.size(); ++index) {
            const auto &worker = placement->workers[index];
            const auto member = ledger.Lease(ids.at(index));
            if (member.at("state") != "queued" || member.at("job_id") != job.id ||
                member.at("run_id") != parent.at("id") || member.at("node_name") != worker.node_name ||
                member.at("gpu_count") != worker.gpu_ids.size() ||
                member.at("budget_id") != parent.at("experiment_budget_id"))
              throw std::invalid_argument("A GPU reservation does not match the training worker.");
          }
        }
        if (!lora_peer.empty()) {
          if (!configuration.contains("lora_peer_gpu_lease_id"))
            return Result(ServiceOutcome::Conflict,
                          {{"message", "Reserve GPU time for both LoRA workers."}});
          const auto peer_lease = TrainingBudgetLedger(db_path).Lease(
              configuration.at("lora_peer_gpu_lease_id"));
          if (peer_lease.at("state") != "queued" ||
              peer_lease.at("job_id") != job.id ||
              peer_lease.at("run_id") != parent.at("id") ||
              peer_lease.at("node_name") != lora_peer ||
              peer_lease.at("gpu_count") != 1 ||
              peer_lease.at("budget_id") != parent.at("experiment_budget_id"))
            return Result(ServiceOutcome::Conflict,
                          {{"message", "The GPU reservation does not match the second LoRA worker."}});
        }
      }
    }
    if (duplicate_store.LoadModelTrainingJob(job.id).has_value() ||
        duplicate_store.LoadModelTrainingRun(job.id).has_value())
      return Result(ServiceOutcome::Conflict, json{{"message", "training id already exists"}});
    if (!job.node_name.empty() && ReadString(body, "output_root").empty()) {
      return Result(ServiceOutcome::Unprocessable,
          json{{"status", "validation_error"},
               {"message", "output_root on the training node is required"}});
    }
    if (placement && !run)
      ReserveStandaloneTrainingGroup(
          duplicate_store, job, *placement,
          TrainingOwnership(duplicate_store, caller).CallerUserId(), configuration, 1);
    job.training_config_json = configuration.dump();
    if (!job.node_name.empty()) {
      job.progress_store_path =
          (std::filesystem::path(artifacts_root) / "training-progress" /
           job.id / "progress.rocksdb")
              .string();
    } else {
      std::filesystem::create_directories(job.output_root);
    }
    TrainingProgressStore progress_store(job.progress_store_path);
    progress_store.Open();
    progress_store.Append(
        "event",
        json{{"phase", "queued"}, {"message", "Training job was queued."}});

    ControllerStore store(db_path);
    store.SaveModelTrainingJobOwner(job.id, TrainingOwnership(store, caller).CallerUserId());
    TrainingArtifacts(store).CommitJob(job);
    if (!job.node_name.empty()) {
      QueueTrainingRun(store, job, artifacts_root, initial_status,
                       caller.component() == "training.workflow");
    }
    return Result(ServiceOutcome::Accepted, json{{"status", "queued"}, {"job", BuildJobPayload(job)}});
  } catch (const TrainingBudgetConflict &error) {
    return Result(ServiceOutcome::Conflict, {{"message", error.what()}});
  } catch (const std::invalid_argument &error) {
    return Result(ServiceOutcome::Unprocessable, json{{"status", "validation_error"}, {"message", error.what()}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InternalError,
        json{{"status", "internal_error"}, {"message", error.what()}});
  }
}

ServiceResult TrainingService::ListJobs(const TrainingCaller& caller,
                                       const std::string& db_path,
                                       const std::map<std::string, std::string>& query) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::Read))
    return *denied;
  try {
    std::optional<std::string> status;
    const auto status_it = query.find("status");
    if (status_it != query.end() && !status_it->second.empty()) {
      status = status_it->second;
    }
    const auto view = query.find("view");
    const bool summary = view != query.end() && view->second == "summary";
    ControllerStore store(db_path);
    json jobs = json::array();
    for (auto job : store.LoadModelTrainingJobs(status)) {
      if (job.hidden) continue;
      ReconcileTrainingJob(store, job);
      jobs.push_back(BuildJobPayload(job, summary));
    }
    return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"jobs", std::move(jobs)}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::InternalError, json{{"status", "internal_error"}, {"message", error.what()}});
  }
}

ServiceResult TrainingService::GetJob(const TrainingCaller& caller,
                                     const std::string& db_path,
                                     const std::string& job_id,
                                     bool include_progress) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::Read))
    return *denied;
  ControllerStore store(db_path);
  auto job = store.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return Result(ServiceOutcome::NotFound, json{{"status", "not_found"}, {"job_id", job_id}});
  }
  ReconcileTrainingJob(store, *job);
  json payload = BuildJobPayload(*job);
  payload["owner_user_id"] = store.LoadModelTrainingJobOwner(job_id);
  if(const auto host=store.LoadRegisteredHost(job->node_name))payload["connection"]={{"state",host->session_state},{"last_heartbeat_at",host->last_heartbeat_at}};
  for(const auto& probe:store.LoadHostAssignments(job->node_name,std::nullopt,"training-reconcile:"+job_id)) {
    if(!payload.contains("reconciliation") || probe.id>payload["reconciliation"].value("id",0)) {
      const auto progress=json::parse(probe.progress_json,nullptr,false);
      payload["reconciliation"]={{"id",probe.id},{"status",ToString(probe.status)},{"result",progress.is_object()?progress.value("probe",json::object()):json::object()}};
    }
  }
  std::optional<HostAssignment> latest_run;
  for (const auto &assignment : store.LoadHostAssignments(
           job->node_name, std::nullopt, "training:" + job_id)) {
    if (assignment.assignment_type != "model-training-run")
      continue;
    if (!latest_run.has_value() || assignment.id > latest_run->id)
      latest_run = assignment;
  }
  const auto config = json::parse(job->training_config_json);
  if (const auto placement = ReadTrainingPlacement(config)) {
    payload["training_workers"] = json::array();
    int offset = 0;
    for (const auto &worker : placement->workers) {
      const auto member = LatestTrainingAssignment(store, worker.node_name, job_id);
      json detail{{"node_name", worker.node_name}, {"gpu_ids", worker.gpu_ids},
                  {"rank_offset", offset},
                  {"status", member ? ToString(member->status) : "unassigned"}};
      if (member) {
        const auto assigned = json::parse(member->desired_state_json);
        detail["output_root"] = assigned.at("output_root");
        if (const auto result = TrainingMemberReport(*member); !result.empty())
          detail["result"] = result;
        if (member->status == HostAssignmentStatus::Failed)
          detail["error_message"] = member->status_message;
        if (const auto probe = TrainingMemberProbe(store, *member, job_id))
          detail["reconciliation"] = {
              {"id", probe->id}, {"status", ToString(probe->status)},
              {"result", TrainingMemberProbeResult(*probe)}};
      }
      payload["training_workers"].push_back(std::move(detail));
      offset += static_cast<int>(worker.gpu_ids.size());
    }
  }
  const auto peer = LoraPeer(config);
  if (!peer.empty()) {
    payload["lora_nodes"] = json::array();
    const auto second = LatestTrainingAssignment(store, peer, job_id);
    for (const auto &[node, member] : {
             std::pair{job->node_name, latest_run}, std::pair{peer, second}}) {
      payload["lora_nodes"].push_back(
          {{"node_name", node},
           {"status", member ? ToString(member->status) : "unassigned"}});
    }
  }
  if (latest_run.has_value()) {
    const auto progress = json::parse(latest_run->progress_json, nullptr, false);
    if (ActiveTrainingStatus(job->status) && progress.is_object())
      payload["assignment_progress"] = progress;
    if (progress.is_object() && progress.contains("report"))
      payload["result"] = progress.at("report");
  }
  if (include_progress || ActiveTrainingStatus(job->status))
    try {
      TrainingProgressStore progress_store(job->progress_store_path);
      progress_store.Open();
      const auto latest = progress_store.Tail("metric", 1);
      if (!latest.empty())
        payload["latest_metrics"] = latest.back().payload;
      if (const auto heartbeat = progress_store.LatestHeartbeat();
          heartbeat.has_value()) {
        payload["latest_heartbeat"] = *heartbeat;
      }
    } catch (const std::exception &error) {
      payload["progress_store_error"] = error.what();
    }
  return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"job", std::move(payload)}});
}

ServiceResult TrainingService::UpdateJobStatus(const TrainingCaller& caller,
                                              const std::string& db_path,
                                              const std::string& job_id,
                                              const std::string& status,
                                              const std::string& phase) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (caller.credentials())
    if (auto rejected = RejectControllerCheckChange(job_id))
      return *rejected;
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  ControllerStore store(db_path);
  if (auto refused = TrainingOwnership(store, caller).RefuseJob(job_id))
    return *refused;
  auto job = store.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return Result(ServiceOutcome::NotFound, json{{"status", "not_found"}, {"job_id", job_id}});
  }
  ReconcileTrainingJob(store, *job);
  if (status == "queued") {
    if (const auto run = TrainingOwnership::OwningRun(store, job_id)) {
      const auto parent = json::parse(run->payload_json);
      if (parent.value("control", "running") != "running" ||
          parent.value("hidden", false))
        return Result(ServiceOutcome::Conflict, json{{"message",
                       "resume the training run before resuming a stage"}});
    }
    if (job->status != "stopped" && job->status != "failed") {
    return Result(ServiceOutcome::Conflict,
        json{{"status", "conflict"}, {"message", "only stopped or failed training can resume"}});
    }
    if (job->node_name.empty())
      return Result(ServiceOutcome::Conflict, json{{"message", "training node is required"}});
    // The caller has the right to change the job. A key with only the
    // training:write scope has no read access.
    const auto detail =
        GetJob(TrainingCaller::Component("training.jobs"), db_path, job_id).payload.at("job");
    const auto report = detail.value("result", json::object());
    for (const auto& assignment : store.LoadHostAssignments(job->node_name, std::nullopt, "training:" + job_id)) {
      if (assignment.assignment_type != "model-training-run") continue;
      if (assignment.status == HostAssignmentStatus::Claimed || assignment.status == HostAssignmentStatus::Pending)
        return Result(ServiceOutcome::Conflict, json{{"message", "The original execution is still active. Reconcile it before retrying."}});
    }
    if (report.value("storage_publication", json::object()).value("status", std::string{}) == "failed") {
      if (!store.RetryFailedHostAssignment(report.value("assignment_id", 0), "retry retained training output publication"))
        return Result(ServiceOutcome::Conflict, json{{"message", "The original publication cannot be retried."}});
      job->status = "queued"; job->phase = "publishing"; job->error_message.clear();
      job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp(); store.UpsertModelTrainingJob(*job);
      return Result(ServiceOutcome::Ok, json{{"job", BuildJobPayload(*job)}});
    }
    auto config = json::parse(job->training_config_json);
    const auto peer = LoraPeer(config);
    if (!peer.empty()) {
      for (const auto &node : {job->node_name, peer}) {
        const auto member = LatestTrainingAssignment(store, node, job_id);
        if (!member || TrainingAssignmentActive(member->status))
          return Result(ServiceOutcome::Conflict,
                        {{"message", "Wait for both original LoRA workers to finish."}});
      }
      (void)LoraHostCapabilities(store, job->node_name);
      (void)LoraPeerWorkspace(store, peer, job_id);
    }
    if (const auto placement = ReadTrainingPlacement(config);
        placement && !TrainingOwnership::OwningRun(store, job_id)) {
      bool confirmed = true;
      for (const auto &worker : placement->workers) {
        const auto member = LatestTrainingAssignment(store, worker.node_name, job_id);
        if (!member || TrainingAssignmentActive(member->status))
          return Result(ServiceOutcome::Conflict, {{"message", "Wait for all original workers to exit."}});
        if (!TrainingMemberConfirmedClosed(store, *member, job_id)) {
          QueueTrainingMemberProbe(store, *member, job_id);
          confirmed = false;
        }
      }
      if (!confirmed)
        return Result(ServiceOutcome::Conflict,
                      {{"message", "Confirming that all original workers exited. Retry when confirmed."}});
      if (job->runner_profile == "naim-executor")
        return Result(ServiceOutcome::Conflict,
                      {{"message", "Use a checked executor checkpoint for every worker."}});
      const auto checkpoint = SelectTrainingGroupCheckpoint(store, *job, *placement);
      if (!checkpoint)
        return Result(ServiceOutcome::Conflict,
                      {{"message", "No compatible retained checkpoint is available on all training workers."}});
      config.erase("training_resume_step");
      if (checkpoint->joint_step)
        config["training_resume_step"] = *checkpoint->joint_step;
      try {
        ReserveStandaloneTrainingGroup(
            store, *job, *placement, store.LoadModelTrainingJobOwner(job_id),
            config, NextTrainingGeneration(store, *job));
      } catch (const TrainingBudgetConflict &error) {
        return Result(ServiceOutcome::Conflict, {{"message", error.what()}});
      }
    } else if (config.contains("gpu_lease_id"))
      return Result(ServiceOutcome::Conflict,
                     {{"message", "Use the block recovery menu to create a "
                                  "separately budgeted attempt."}});
    if(const auto owner=TrainingOwnership::OwningRun(store,job_id)) {
      const auto parent=json::parse(owner->payload_json);
      if(parent.contains("graph")) {
        bool checkpoint=false;for(const auto& item:report.value("checkpoints",json::array()))checkpoint|=item.value("resumable",false);
        if(!checkpoint)return Result(ServiceOutcome::Conflict,{{"message","No verified checkpoint is available. Start a new attempt from the block recovery menu."}});
        const auto budget=TrainingWorkflowBudget(store,parent);
        const auto count=config.value("gpu_ids",json::array()).size();
        if(count) {
          const double allowance=std::min(config.value("workflow_reserved_hours",0.0),budget.at("remaining_hours").get<double>());
          const double seconds=allowance*3600/count;
          if(seconds<=10)return Result(ServiceOutcome::Conflict,{{"message","The remaining run budget is too small to resume."}});
          config["workflow_reserved_hours"]=allowance;config["workflow_deadline_seconds"]=seconds;
          if (config.value("completion_policy", std::string{}) == "training_limit")
            config["max_runtime_seconds"]=std::max(1.0,seconds-30);
        }
      }
    }
    config["resume_from_checkpoint"] = true;
    job->training_config_json = config.dump();
    job->error_message.clear();
    job->status = status;
    job->phase = phase;
    job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    try {
      TrainingArtifacts(store).CommitJob(*job);
    } catch (const std::invalid_argument &error) {
      return Result(ServiceOutcome::Conflict, {{"message", error.what()}});
    }
    QueueTrainingRun(store, *job,
                     std::filesystem::path(job->progress_store_path)
                         .parent_path()
                         .parent_path()
                         .parent_path()
                         .string());
  } else if (status == "stopping") {
    if (job->status != "queued" && job->status != "running" &&
        job->status != "stopping") {
      return Result(ServiceOutcome::Conflict, json{{"status", "conflict"},
                                 {"message", "training is not active"}});
    }
    if (job->status == "stopping")
      return Result(ServiceOutcome::Ok,
                       json{{"status", "ok"}, {"job", BuildJobPayload(*job)}});
    const auto config = json::parse(job->training_config_json);
    const auto peer = LoraPeer(config);
    std::vector<std::string> workers{job->node_name};
    if (!peer.empty())
      workers.push_back(peer);
    if (const auto placement = ReadTrainingPlacement(config))
      for (std::size_t index = 1; index < placement->workers.size(); ++index)
        workers.push_back(placement->workers[index].node_name);
    std::vector<HostAssignment> commands;
    for (const auto &node : workers) {
      const auto member = LatestTrainingAssignment(store, node, job_id);
      HostAssignment command;
      command.node_name = node;
      command.plane_name = "training-control:" + job->id;
      command.desired_generation = NextTrainingGeneration(store, *job);
      command.assignment_type = "model-training-control";
      command.desired_state_json = json{
          {"job_id", job->id},
          {"output_root", member ? json::parse(member->desired_state_json).at("output_root")
                                 : json(job->output_root)},
          {"action", "stop"},
          {"assignment_id", member ? member->id : 0}}.dump();
      commands.push_back(std::move(command));
    }
    store.EnqueueHostAssignments(commands, "stop training job");
  }
  job->status = status;
  job->phase = phase;
  job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(*job);
  try {
    TrainingProgressStore progress_store(job->progress_store_path);
    progress_store.Open();
    progress_store.Append(
        "event",
        json{{"phase", phase}, {"message", "Training job status changed."}});
  } catch (...) {
  }
  return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"job", BuildJobPayload(*job)}});
}

ServiceResult TrainingService::HideJob(const TrainingCaller& caller,
                                      const std::string& db_path,
                                      const std::string& job_id) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (caller.credentials())
    if (auto rejected = RejectControllerCheckChange(job_id))
      return *rejected;
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  ControllerStore store(db_path);
  if (auto refused = TrainingOwnership(store, caller).RefuseJob(job_id))
    return *refused;
  if (TrainingOwnership::OwningRun(store, job_id))
    return Result(ServiceOutcome::Conflict,
        json{{"message",
              "this stage belongs to a training run; hide the run instead"}});
  auto job = store.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return Result(ServiceOutcome::NotFound, json{{"status", "not_found"}, {"job_id", job_id}});
  }
  job->hidden = true;
  job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(*job);
  return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"job", BuildJobPayload(*job)}});
}

ServiceResult TrainingService::DeleteJob(const TrainingCaller& caller,
                                        const std::string& db_path,
                                        const std::string& job_id) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (caller.credentials())
    if (auto rejected = RejectControllerCheckChange(job_id))
      return *rejected;
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::TrainingChange))
    return *denied;
  ControllerStore store(db_path);
  if (auto refused = TrainingOwnership(store, caller).RefuseJob(job_id))
    return *refused;
  if (TrainingOwnership::OwningRun(store, job_id))
    return Result(ServiceOutcome::Conflict,
        json{{"message",
              "this stage belongs to a training run; hide the run instead"}});
  const auto job = store.LoadModelTrainingJob(job_id);
  if (job.has_value() && !IsTerminalStatus(job->status) &&
      job->status != "stopped") {
    return Result(ServiceOutcome::Conflict, json{{"status", "conflict"},
                  {"message", "stop training before deleting its metadata"}});
  }
  const bool deleted = store.DeleteModelTrainingJob(job_id);
  return Result(deleted ? ServiceOutcome::Ok : ServiceOutcome::NotFound, json{{"status", deleted ? "deleted" : "not_found"}});
}

ServiceResult TrainingService::ReadProgress(const TrainingCaller& caller,
                                           const std::string& db_path,
                                           const std::string& job_id,
                                           const std::string& kind,
                                           const std::map<std::string, std::string>& query) const {
  std::lock_guard<std::recursive_mutex> lock(training_run_mutex);
  if (auto denied = TrainingAccess::Check(db_path, caller, TrainingAccess::Need::Read))
    return *denied;
  ControllerStore store(db_path);
  const auto job = store.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return Result(ServiceOutcome::NotFound, json{{"status", "not_found"}, {"job_id", job_id}});
  }
  try {
    TrainingProgressStore progress_store(job->progress_store_path);
    progress_store.Open();
    const auto after = QueryUint64(query, "after", 0);
    const auto limit = QuerySize(query, "limit", 200);
    json events = json::array();
    const auto mode = query.find("mode");
    const auto records = mode != query.end() && mode->second == "tail"
        ? progress_store.Tail(kind, limit)
        : mode != query.end() && mode->second == "sample"
        ? progress_store.Sample(kind, limit) : progress_store.Read(kind, after, limit);
    for (const auto& event : records) {
      events.push_back(
          json{{"sequence", event.sequence}, {"kind", event.kind}, {"payload", event.payload}});
    }
    return Result(ServiceOutcome::Ok, json{{"status", "ok"}, {"events", std::move(events)}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::Unavailable,
        json{{"status", "progress_store_unavailable"}, {"message", error.what()}});
  }
}

}  // namespace naim::controller
