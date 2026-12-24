#include "naim/host/app/hostd_training_runtime_command_support.h"

#include "naim/host/app/hostd_mount_roots.h"
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <set>
#include <stdexcept>

namespace naim::hostd {

bool HostdTrainingRuntimeCommandSupport::UsesSharedGpuMemory(
    const std::string &memory_query) {
  const auto first = memory_query.find(',');
  const auto second = memory_query.find(',', first == std::string::npos ? 0 : first + 1);
  if (first == std::string::npos || second == std::string::npos)
    return false;
  const auto memory = HostdCommandSupport().Trim(
      memory_query.substr(first + 1, second - first - 1));
  return (memory == "N/A" || memory == "[N/A]") &&
         memory_query.substr(second + 1).find("GB10") != std::string::npos;
}

namespace {

std::string RequiredString(const nlohmann::json &payload,
                           const std::string &key) {
  const std::string value = payload.value(key, std::string{});
  if (value.empty()) {
    throw std::runtime_error("model-training-run payload is missing " + key);
  }
  return value;
}

void CheckVolumePath(const std::string& path) {
  const auto root_name = std::filesystem::path(path).root_name().string();
  if (path.find(':', root_name.size()) != std::string::npos ||
      std::any_of(path.begin(), path.end(), [](unsigned char ch) { return ch < 32 || ch == 127; })) {
    throw std::runtime_error("Training bind mount path contains an unsupported character.");
  }
}

std::string MountParent(const HostdCommandSupport &command_support,
                        const std::string &source_path, bool read_only,
                        std::set<std::string> &mounted,
                        const TrainingPaths &paths,
                        const HostdMountRoots &roots) {
  std::filesystem::path path(source_path);
  if (path.empty() || !path.is_absolute()) {
    return {};
  }
  std::error_code error;
  const std::filesystem::path mount_path =
      std::filesystem::is_directory(path, error) && !error ? path
                                                           : path.parent_path();
  paths.ValidateMount(mount_path);
  roots.Validate(mount_path);
  CheckVolumePath(mount_path.string());
  if (mount_path == "/")
    throw std::runtime_error("training must not mount the host root");
  if (mount_path.empty() || !std::filesystem::exists(mount_path, error) ||
      error) {
    return {};
  }
  if (!mounted.insert(mount_path.string()).second)
    return {};
  return " -v " + command_support.ShellQuote(mount_path.string() + ":" +
                                             mount_path.string() +
                                             (read_only ? ":ro" : ":rw"));
}

} // namespace

std::string HostdTrainingRuntimeCommandSupport::ContainerName(
    const nlohmann::json &payload) {
  return "naim-training-" +
         naim::ComputeSha256Hex(payload.value("node_name", std::string{}) +
                                ":" + payload.value("job_id", std::string{}))
             .substr(0, 12) +
         "-" + std::to_string(payload.value("assignment_id", 0));
}

void HostdTrainingRuntimeCommandSupport::ValidatePayload(const nlohmann::json& payload) {
  RequiredString(payload, "job_id");
  RequiredString(payload, "base_model_path");
  RequiredString(payload, "dataset_source");
  RequiredString(payload, "output_root");
  for (const std::string key :
       {"base_model_path", "dataset_source", "output_root"}) {
    const std::filesystem::path path(payload.at(key).get<std::string>());
    if (!path.is_absolute() || path.lexically_normal() == "/") {
      throw std::runtime_error(
          "training path must be absolute and must not be root: " + key);
    }
  }
  TrainingPaths(payload.at("_training_path_context"))
      .ValidateOutput(payload.at("output_root").get<std::string>());
  const auto config =
      payload.value("training_config", nlohmann::json::object());
  const auto devices = config.value("gpu_ids", nlohmann::json::array());
  if (!devices.is_array() ||
      (!config.value("dry_run", false) && payload.value("method", "") != "dataset_prepare" && devices.empty())) {
    throw std::runtime_error(
        "real training requires explicit training_config.gpu_ids");
  }
  std::set<std::string> selected;
  for (const auto &item : devices) {
    if (!item.is_string())
      throw std::runtime_error("GPU ids must be strings");
    const auto id = item.get<std::string>();
    if (id.empty() ||
        !std::all_of(
            id.begin(), id.end(),
            [](unsigned char ch) { return std::isalnum(ch) || ch == '-'; }) ||
        !selected.insert(id).second) {
      throw std::runtime_error(
          "GPU ids must be unique device indices or UUIDs");
    }
  }
}

std::string HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(
    const nlohmann::json &payload) {
  std::string image = payload.value("training_image", std::string{});
  if (image.empty())
    image = payload.value("training_config", nlohmann::json::object())
                .value("training_image", std::string{});
  if (image.empty()) {
    if (const char *env_image = std::getenv("NAIM_TRAINING_IMAGE");
        env_image != nullptr && !std::string(env_image).empty()) {
      image = env_image;
    }
  }
  if (image.empty()) {
    image = "naim/training-runtime:dev";
  }
  return image;
}

std::string HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
    const HostdCommandSupport &command_support, const nlohmann::json &payload,
    const std::filesystem::path &job_file, const std::string &image,
    bool checkpoint_harvest, bool result_finalization) {
  const bool cpu_only = checkpoint_harvest || result_finalization;
  ValidatePayload(payload);
  const std::string job_id = payload.value("job_id", std::string{});
  const std::string base_model_path =
      payload.value("base_model_path", std::string{});
  const std::string dataset_source =
      payload.value("dataset_source", std::string{});
  const std::string output_root = payload.value("output_root", std::string{});
  const std::filesystem::path output_path(output_root);
  const auto& path_context = payload.at("_training_path_context");
  const TrainingPaths paths(path_context);
  const HostdMountRoots mount_roots("NAIM_NODE_TRAINING_MOUNT_ROOTS",
                                  {path_context.at("storage_root").get<std::string>()});
  mount_roots.Validate(output_path);
  CheckVolumePath(output_path.string());

  const auto config =
      payload.value("training_config", nlohmann::json::object());
  if (cpu_only &&
      (payload.value("runner_profile", "") != "naim-executor" ||
       image.find("@sha256:") == std::string::npos ||
       (config.value("executor_manifest", nlohmann::json::object())
                    .value("image", std::string{}) != image &&
        (!result_finalization ||
         payload.value("result_finalization_image", std::string{}) != image))))
    throw std::runtime_error(
        "Checkpoint recovery requires the pinned executor image.");
  const auto devices = cpu_only
                           ? nlohmann::json::array()
                           : config.value("gpu_ids", nlohmann::json::array());
  const auto assignment_id = payload.value("assignment_id", 0);
  if (!cpu_only && config.contains("gpu_lease_id") &&
      (!payload.contains("gpu_lease_deadline_monotonic_ms") ||
       !payload.at("gpu_lease_deadline_monotonic_ms").is_number_integer() ||
       payload.at("gpu_lease_deadline_monotonic_ms").get<std::int64_t>() <= 0 ||
       payload.value("gpu_lease_boot_id", std::string{}).empty()))
    throw std::runtime_error("Activate the GPU lease before container launch.");
  std::set<std::string> mounted;
  const auto mount_parent = [&](const HostdCommandSupport &support,
                                const std::string &source, bool read_only,
                                std::set<std::string> &mounts) {
    return MountParent(support, source, read_only, mounts, paths, mount_roots);
  };
  std::string command =
      command_support.ResolvedDockerCommand() +
      (cpu_only
           ? " run --rm --runtime=runc --network none --cpus=2 --memory=4g "
             "-e NVIDIA_VISIBLE_DEVICES=void -e CUDA_VISIBLE_DEVICES= "
             "--shm-size=1g"
           : " run --detach --shm-size=1g");
  if (!cpu_only && (devices.empty() || config.value("dry_run", false)))
    command += " --runtime=runc -e NVIDIA_VISIBLE_DEVICES=void "
               "-e CUDA_VISIBLE_DEVICES=";
  command += " --name " +
             command_support.ShellQuote(ContainerName(payload) +
                                        (result_finalization  ? "-finalize"
                                         : checkpoint_harvest ? "-checkpoint"
                                                              : ""));
  if (result_finalization)
    command +=
        " --label " + command_support.ShellQuote("naim.training.assignment=" +
                                                 std::to_string(assignment_id));
  if (!cpu_only)
    for (const auto &label :
         {std::string("naim.training.node=") +
              payload.value("node_name", std::string{}),
          std::string("naim.training.assignment=") +
              std::to_string(assignment_id),
          std::string("naim.training.job=") + job_id,
          std::string("naim.training.gpu_ids=") +
              [&]() {
                std::string ids;
                for (const auto &device : devices) {
                  if (!ids.empty())
                    ids += ",";
                  ids += device.get<std::string>();
                }
                return ids;
              }(),
          std::string("naim.training.output=") + output_root}) {
      command += " --label " + command_support.ShellQuote(label);
    }
  if (!devices.empty() && !config.value("dry_run", false)) {
    std::string list;
    for (const auto &device : devices) {
      if (!list.empty())
        list += ",";
      list += device.get<std::string>();
    }
    command +=
        " --gpus " + command_support.ShellQuote("\"device=" + list + "\"");
  }
  const auto credentials =
      cpu_only ? std::string{}
               : payload.value("training_credentials_file", std::string{});
  if (!credentials.empty()) {
    CheckVolumePath(credentials);
    const std::filesystem::path file(credentials);
    if (!file.is_absolute() || !std::filesystem::is_regular_file(file) ||
        std::filesystem::is_symlink(file))
      throw std::runtime_error(
          "The private Training credential file is unavailable.");
    if ((std::filesystem::status(file).permissions() &
         (std::filesystem::perms::group_all |
          std::filesystem::perms::others_all)) != std::filesystem::perms::none)
      throw std::runtime_error(
          "The Training credential file has public permissions.");
    command += " --label " + command_support.ShellQuote(
                                 "naim.training.credentials=" + credentials);
    command +=
        " -v " + command_support.ShellQuote(
                     credentials + ":/run/naim/training-credentials.json:ro");
    command +=
        " -e "
        "NAIM_TRAINING_CREDENTIALS_FILE=/run/naim/training-credentials.json";
  }
  command +=
      " -e " + command_support.ShellQuote("NAIM_TRAINING_JOB_ID=" + job_id);
  command += " -e " + command_support.ShellQuote("NAIM_TRAINING_OUTPUT_ROOT=" +
                                                 output_root);
  command += " -e " +
             command_support.ShellQuote("NAIM_TRAINING_RUNTIME_IMAGE=" + image);
  const auto verification_root =
      output_path.parent_path() / "verification-cache";
  paths.ValidateOutput(verification_root);
  std::filesystem::create_directories(verification_root);
  command +=
      mount_parent(command_support, verification_root.string(), false, mounted);
  command +=
      " -e " + command_support.ShellQuote("NAIM_TRAINING_VERIFICATION_ROOT=" +
                                          verification_root.string());
  const bool preparation = payload.value("method", "") == "dataset_prepare" &&
                           !config.value("input_preparation", false) &&
                           !config.value("checkpoint_export", false);
  if (preparation && config.value("dataset_recipe", nlohmann::json::object())
                             .value("type", "") == "hub_speech") {
    const auto source_cache =
        output_path.parent_path() / "source-download-cache";
    paths.ValidateOutput(source_cache);
    std::filesystem::create_directories(source_cache);
    command +=
        mount_parent(command_support, source_cache.string(), false, mounted);
  }
  const bool executor = payload.value("runner_profile", "") == "naim-executor";
  if (executor) {
    for (const auto &path :
         config.value("executor_mounts", nlohmann::json::array()))
      command +=
          mount_parent(command_support, path.get<std::string>(), true, mounted);
    for (const auto &reference :
         config.value("executor_archives", nlohmann::json::array()))
      command += mount_parent(command_support,
                              reference.at("cache_root").get<std::string>(),
                              true, mounted);
    std::size_t input_count = 0;
    std::function<void(const nlohmann::json &, int)> mount_input =
        [&](const nlohmann::json &input, int depth) {
          if (input.is_array()) {
            if (depth >= 32 || ++input_count > 4096 || input.size() > 256)
              throw std::runtime_error("The input artifact list is too large.");
            for (const auto &child : input)
              mount_input(child, depth + 1);
            return;
          }
          if (!input.is_object() || !input.contains("path"))
            return;
          if (depth >= 32 || ++input_count > 4096)
            throw std::runtime_error(
                "The executor input dependency graph is too large.");
          if (input.value("artifact_contract_version", nlohmann::json(0)) != 2)
            throw std::runtime_error("Import this executor input into artifact "
                                     "contract v2 before mounting it.");
          if (input.value("transfer", nlohmann::json::object())
                  .value("type", std::string{}) == "files-v2")
            throw std::runtime_error("Prepare checked input files before "
                                     "starting the executor container.");
          if (!input.contains("transfer")) {
            command += mount_parent(command_support,
                                    input.at("path").get<std::string>(), true,
                                    mounted);
            if (input.contains("manifest_path"))
              command += mount_parent(
                  command_support, input.at("manifest_path").get<std::string>(),
                  true, mounted);
          }
          const auto bindings =
              input.value("dependency_bindings", nlohmann::json::object());
          if (!bindings.is_object())
            throw std::runtime_error(
                "Executor dependency bindings must be an object.");
          for (const auto &child : bindings)
            mount_input(child, depth + 1);
        };
    for (const auto &input :
         config.value("executor_inputs", nlohmann::json::object()))
      mount_input(input, 0);
  }
  if (!executor && !preparation && !config.value("input_preparation", false))
    command += mount_parent(command_support, base_model_path, true, mounted);
  const std::string dataset_root = config.value("dataset_root", std::string{});
  const bool cache_ready =
      !dataset_root.empty() &&
      std::filesystem::exists(std::filesystem::path(dataset_root) / "prepared" /
                              "dataset-version.json");
  if (!executor && !preparation &&
      (dataset_root.empty() ? dataset_source : dataset_root) != output_root)
    command += mount_parent(
        command_support, dataset_root.empty() ? dataset_source : dataset_root,
        !config.value("input_preparation", false) &&
            (!config.contains("dataset_artifact") || cache_ready),
        mounted);
  const auto initial_reader =
      config.value("initial_reader_path", std::string{});
  if (!initial_reader.empty())
    command += mount_parent(command_support, initial_reader, true, mounted);
  for (const auto &key :
       {"feature_cache_path", "vocabulary_root", "adapter_path",
        "model_cache_root", "checkpoint_path", "calibration_resume_root"}) {
    const auto path = config.value(key, std::string{});
    if (!path.empty())
      command +=
          mount_parent(command_support, path,
                       !config.value("input_preparation", false), mounted);
  }
  for (const auto &candidate :
       config.value("calibration_checkpoints", nlohmann::json::array()))
    command +=
        mount_parent(command_support, candidate.at("path").get<std::string>(),
                     true, mounted);
  for (const auto &path :
       config.value("feature_cache_paths", nlohmann::json::array())) {
    command +=
        mount_parent(command_support, path.get<std::string>(), true, mounted);
  }
  const auto sources =
      preparation ? config.value("dataset_recipe", nlohmann::json::object())
                        .value("sources", nlohmann::json::array())
                  : config.value("dataset_sources", nlohmann::json::array());
  for (const auto &source : sources) {
    const auto root = source.at("dataset_root").get<std::string>();
    const auto cache = source.value("cache_root", std::string{});
    const bool ready = std::filesystem::exists(std::filesystem::path(root) /
                                               "dataset-version.json");
    command += mount_parent(command_support, cache.empty() ? root : cache,
                            !config.value("input_preparation", false) &&
                                (cache.empty() || ready),
                            mounted);
  }
  const auto budget_path = config.value("gpu_budget_path", std::string{});
  if (!budget_path.empty())
    command += mount_parent(command_support, budget_path, false, mounted);
  command += " -v " + command_support.ShellQuote(output_path.string() + ":" +
                                                 output_path.string() + ":rw");
  command += " " + command_support.ShellQuote(image);
  if (cpu_only) {
    command += " python3 " +
               std::string(result_finalization
                               ? "/runtime/training/executor_finalization.py"
                               : "/runtime/training/checkpoint_harvest.py") +
               " --job-file " + command_support.ShellQuote(job_file.string());
    return command;
  }
  if (payload.contains("gpu_lease_deadline_monotonic_ms")) {
    command += " python3 /runtime/training/lease_watchdog.py --job-file " +
               command_support.ShellQuote(job_file.string()) + " --";
  } else if (config.contains("workflow_deadline_seconds")) {
    const auto seconds =
        std::max(1, static_cast<int>(std::floor(
                        config.at("workflow_deadline_seconds").get<double>())) -
                        5);
    command += " timeout --signal=TERM --kill-after=5s " +
               std::to_string(seconds) + "s";
  }
  command += !executor && devices.size() > 1 && !config.value("dry_run", false)
                 ? " torchrun --standalone --nproc_per_node=" +
                       std::to_string(devices.size()) +
                       " /runtime/training/runner.py --job-file "
                 : " python3 /runtime/training/runner.py --job-file ";
  command += command_support.ShellQuote(job_file.string());
  return command;
}

} // namespace naim::hostd
