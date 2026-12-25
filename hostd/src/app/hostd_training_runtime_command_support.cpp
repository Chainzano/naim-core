#include "naim/host/app/hostd_training_runtime_command_support.h"
#include "naim/host/app/hostd_lora_profile.h"

#include "naim/host/app/hostd_kfd_topology.h"
#include "naim/host/app/hostd_mount_roots.h"
#include "naim/host/app/hostd_training_group_support.h"
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <stdexcept>

#ifdef __linux__
#include <sys/stat.h>
#include <sys/sysmacros.h>
#endif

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

constexpr std::string_view kRenderPrefix = "/dev/dri/renderD";
int RocmIndex(const std::string &text) {
  int value = -1;
  const auto *end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc{} || stop != end || value < 0 ||
      std::to_string(value) != text) {
    throw std::runtime_error("ROCm training requires canonical numeric GPU indices.");
  }
  return value;
}

#ifdef __linux__
struct stat ReadGpuCharacterDevice(const std::filesystem::path &path) {
  struct stat result{};
  if (::lstat(path.c_str(), &result) != 0 || !S_ISCHR(result.st_mode) ||
      result.st_uid != 0)
    throw std::runtime_error("Training GPU device is unavailable: " + path.string());
  return result;
}

std::uint64_t ReadMemoryBytes(const std::filesystem::path &path) {
  std::ifstream input(path);
  std::string text;
  if (!(input >> text))
    throw std::runtime_error("Cannot read AMD GPU memory: " + path.string());
  std::uint64_t value = 0;
  const auto *end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc{} || stop != end)
    throw std::runtime_error("Cannot read AMD GPU memory: " + path.string());
  return value;
}
#endif

void CheckVolumePath(const std::string& path) {
  const auto root_name = std::filesystem::path(path).root_name().string();
  if (path.find(':', root_name.size()) != std::string::npos ||
      std::any_of(path.begin(), path.end(), [](unsigned char ch) { return ch < 32 || ch == 127; })) {
    throw std::runtime_error("Training bind mount path contains an unsupported character.");
  }
}

std::string PairOptions(const HostdCommandSupport &support,
                        const nlohmann::json &job, const std::string &image) {
  namespace fs = std::filesystem;
  if (!LoraPairEnabled() || image != std::getenv("NAIM_TRAINING_IMAGE"))
    throw std::runtime_error("Configure trusted local LoRA profiles and image.");
  const auto &group = job.at("lora_group");
  const auto &config = job.at("training_config");
  const int rank = group.at("rank");
  const std::string primary = group.at("primary_node");
  const std::string peer = group.at("peer_node");
  if (group.at("world_size") != 2 || (rank != 0 && rank != 1) ||
      group.at("id").get<std::string>().empty() || primary == peer ||
      job.at("node_name") != (rank == 0 ? primary : peer) ||
      job.at("method") != "sft_lora" || job.at("runner_profile") != "hf-trl-sft" ||
      config.at("gpu_ids").size() != 1 || config.value("dry_run", false) ||
      config.value("trust_remote_code", false) || config.contains("executor_manifest") ||
      config.contains("input_preparation") || config.contains("checkpoint_export") ||
      config.contains("inspection_only") || (rank && config.contains("storage_publication")))
    throw std::runtime_error("Invalid two-node LoRA assignment.");
  const std::string &other = rank == 0 ? peer : primary;
  if (other.empty() || other.front() == '.' ||
      !std::all_of(other.begin(), other.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
      }))
    throw std::runtime_error("Invalid LoRA profile name.");
  const auto profile = fs::path(std::getenv("NAIM_LORA_PROFILES")) / other;
  CheckVolumePath(profile.string());
  if (!fs::is_directory(fs::symlink_status(profile)))
    throw std::runtime_error("Missing LoRA peer profile.");
  std::string options;
  for (const std::string name : {"identity.pem", "key.pem", "peer.pem", "endpoint.json"}) {
    const auto file = profile / name;
    const auto status = fs::symlink_status(file);
    if (!fs::is_regular_file(status) ||
        (name == "key.pem" && (status.permissions() &
         (fs::perms::group_all | fs::perms::others_all)) != fs::perms::none))
      throw std::runtime_error("Missing or insecure LoRA profile file: " + name);
    options += " -v " + support.ShellQuote(file.string() + ":/run/naim/lora/" + name + ":ro");
  }
  if (rank == 0) {
    std::ifstream input(profile / "endpoint.json");
    nlohmann::json endpoint;
    input >> endpoint;
    const auto ip = endpoint.at("host").get<std::string>();
    if (ip.empty() || ip == "0.0.0.0" || ip.find_first_not_of("0123456789.") != std::string::npos)
      throw std::runtime_error("Select the primary LAN address for LoRA.");
    options += " --publish " + support.ShellQuote(ip + ":39546:39546/tcp");
  }
  return options;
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
  const auto backend = payload.value("training_gpu_backend", std::string("cuda"));
  if (backend != "cuda" && backend != "rocm")
    throw std::runtime_error("Training GPU backend must be cuda or rocm.");
  std::set<std::string> selected;
  for (const auto &item : devices) {
    if (!item.is_string())
      throw std::runtime_error("GPU ids must be strings");
    const auto id = item.get<std::string>();
    if (backend == "rocm" && id.starts_with(kRenderPrefix)) {
      if (RocmIndex(id.substr(kRenderPrefix.size())) < 128 || !selected.insert(id).second)
        throw std::runtime_error("Invalid or repeated AMD render device.");
      continue;
    }
    if (id.empty() ||
        !std::all_of(
            id.begin(), id.end(),
            [](unsigned char ch) { return std::isalnum(ch) || ch == '-'; }) ||
        !selected.insert(id).second) {
      throw std::runtime_error(
          "GPU ids must be unique device indices or UUIDs");
    }
    if (backend == "rocm")
      (void)RocmIndex(id);
  }
}

std::vector<unsigned int> HostdTrainingRuntimeCommandSupport::AdmitRocmDevices(
    const nlohmann::json &config,
    std::optional<std::uint64_t> available_host_mib) {
#ifdef __linux__
  const auto &ids = config.at("gpu_ids");
  if (ids.empty())
    return {};
  (void)ReadGpuCharacterDevice("/dev/kfd");
  const HostdKfdTopology topology;
  constexpr std::uint64_t mib = 1024ULL * 1024ULL;
  const auto minimum_gpu = config.value("min_free_gpu_mib", std::uint64_t{4096});
  const auto minimum_host = config.value("min_free_host_mib", std::uint64_t{0});
  std::vector<unsigned int> render_minors;
  std::set<unsigned int> unique_minors;
  std::uint64_t shared_count = 0;
  for (const auto &id : ids) {
    const auto &selector = id.get_ref<const std::string &>();
    const auto node = selector.starts_with(kRenderPrefix)
                          ? topology.FindGpuByRenderMinor(RocmIndex(selector.substr(kRenderPrefix.size())))
                          : topology.FindGpuByIndex(RocmIndex(selector));
    if (!node || !node->render_minor || !unique_minors.insert(*node->render_minor).second)
      throw std::runtime_error("No distinct AMD render device for selected training GPU.");
    const auto render_name = "renderD" + std::to_string(*node->render_minor);
    const auto device = ReadGpuCharacterDevice(std::filesystem::path("/dev/dri") /
                                               render_name);
    if (major(device.st_rdev) != 226 || minor(device.st_rdev) != *node->render_minor)
      throw std::runtime_error("The AMD render device does not match KFD topology.");
    const auto sys_device = std::filesystem::path("/sys/class/drm") /
                            render_name / "device";
    std::ifstream vendor_file(sys_device / "vendor");
    std::string vendor;
    if (!(vendor_file >> vendor) || vendor != "0x1002")
      throw std::runtime_error("The selected render device is not an AMD GPU.");
    const auto vram_total = ReadMemoryBytes(sys_device / "mem_info_vram_total");
    const auto vram_used = ReadMemoryBytes(sys_device / "mem_info_vram_used");
    // Match telemetry's distinction between the dedicated VRAM carve-out
    // and the larger shared GTT pool on an APU.
    const bool shared = node->local_memory_bytes - node->local_memory_bytes / 2 >
                        vram_total;
    auto total = vram_total;
    auto used = vram_used;
    if (shared) {
      ++shared_count;
      total = node->local_memory_bytes;
      const auto gtt_used = ReadMemoryBytes(sys_device / "mem_info_gtt_used");
      used += std::min(gtt_used, UINT64_MAX - used);
    }
    const auto free_mib = (total - std::min(used, total)) / mib;
    if (free_mib < minimum_gpu)
      throw std::runtime_error("Selected AMD training GPU has insufficient free memory.");
    render_minors.push_back(*node->render_minor);
  }
  if (shared_count && (!available_host_mib || *available_host_mib < minimum_host ||
                       (*available_host_mib - minimum_host) / shared_count < minimum_gpu))
    throw std::runtime_error("Selected AMD shared-memory GPUs have insufficient system RAM.");
  return render_minors;
#else
  (void)config;
  (void)available_host_mib;
  throw std::runtime_error("ROCm training requires the Linux host runtime.");
#endif
}

std::string HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(
    const nlohmann::json &payload) {
  if (payload.contains("training_group"))
    return ResolveTrainingGroupImage(payload);
  if (payload.contains("lora_group")) {
    if (!LoraPairEnabled())
      throw std::runtime_error("Configure NAIM_LORA_PROFILES and NAIM_TRAINING_IMAGE.");
    return std::getenv("NAIM_TRAINING_IMAGE");
  }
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
    if (payload.value("training_gpu_backend", "") == "rocm")
      throw std::runtime_error(
          "Set a ROCm Training image on the assignment or in NAIM_TRAINING_IMAGE.");
    image = "naim/training-runtime:dev";
  }
  return image;
}

std::string HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
    const HostdCommandSupport &command_support, const nlohmann::json &payload,
    const std::filesystem::path &job_file, const std::string &image,
    bool checkpoint_harvest, bool result_finalization,
    const std::vector<unsigned int> &rocm_render_minors) {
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
    if (payload.value("training_gpu_backend", "") == "rocm") {
      const std::set<unsigned int> unique(rocm_render_minors.begin(),
                                          rocm_render_minors.end());
      if (unique.size() != devices.size() ||
          unique.size() != rocm_render_minors.size() || *unique.begin() < 128)
        throw std::runtime_error("Admit each AMD training GPU before container launch.");
      command += " --runtime=runc -e NVIDIA_VISIBLE_DEVICES=void"
                 " --device /dev/kfd:/dev/kfd:rw";
      // Linux restricts the runtime to these render nodes. ROCm uses its
      // own ordinals for the devices accessible inside this container.
      for (const auto minor : rocm_render_minors) {
        const auto device = "/dev/dri/renderD" + std::to_string(minor);
        command += " --device " + command_support.ShellQuote(device + ":" + device + ":rw");
      }
    } else {
      std::string list;
      for (const auto &device : devices) {
        if (!list.empty())
          list += ",";
        list += device.get<std::string>();
      }
      command +=
          " --gpus " + command_support.ShellQuote("\"device=" + list + "\"");
    }
  }
  if (!cpu_only && payload.contains("training_group"))
    command += TrainingGroupDockerOptions(command_support, payload, image);
  else if (!cpu_only && payload.contains("lora_group"))
    command += PairOptions(command_support, payload, image);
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
  if ((payload.contains("training_group") ||
       (payload.contains("lora_group") && config.contains("resume_from_checkpoint"))) &&
      config.contains("previous_output_root")) {
    const auto previous = config.at("previous_output_root").get<std::string>();
    if (!std::filesystem::is_directory(previous))
      throw std::runtime_error("LoRA checkpoint workspace is unavailable.");
    command += mount_parent(command_support, previous, true, mounted);
  }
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
  command += !executor && !payload.contains("training_group") && devices.size() > 1 &&
                     !config.value("dry_run", false)
                 ? " torchrun --standalone --nproc_per_node=" +
                       std::to_string(devices.size()) +
                       " /runtime/training/runner.py --job-file "
                 : " python3 /runtime/training/runner.py --job-file ";
  command += command_support.ShellQuote(job_file.string());
  return command;
}

} // namespace naim::hostd
