#include "naim/planning/planner.h"

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "naim/runtime/infer_runtime_config.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/worker_group_topology.h"

namespace naim {

namespace {

bool UsesLlamaRpcRuntime(const DesiredState& state) {
  return state.inference.runtime_engine == "llama.cpp" &&
         state.inference.distributed_backend == "llama_rpc";
}

bool UsesVllmRuntime(const DesiredState& state) {
  return state.inference.runtime_engine == "vllm";
}

std::optional<ComposeVolume> BuildDirectModelCacheVolume(
    const DesiredState& state,
    const InstanceSpec& instance) {
  if (!(state.inference.runtime_engine == "llama.cpp" || UsesVllmRuntime(state)) ||
      (instance.role != InstanceRole::Infer &&
       instance.role != InstanceRole::Worker) ||
      !state.bootstrap_model.has_value() || !state.bootstrap_model->local_path.has_value() ||
      state.bootstrap_model->materialization_mode != "reference") {
    return std::nullopt;
  }
  const std::string& local_path = *state.bootstrap_model->local_path;
  if (local_path.empty() || local_path.front() != '/') {
    return std::nullopt;
  }
  return ComposeVolume{local_path, local_path, true};
}

bool IsLoopbackHost(std::string_view host) {
  return host == "localhost" || host == "::1" || host == "0:0:0:0:0:0:0:1" ||
         host.starts_with("127.");
}

std::string HostFromUrl(std::string_view url) {
  const auto scheme = url.find("://");
  if (scheme != std::string_view::npos) {
    url.remove_prefix(scheme + 3);
  }
  url = url.substr(0, url.find('/'));
  const auto user_info = url.rfind('@');
  if (user_info != std::string_view::npos) {
    url.remove_prefix(user_info + 1);
  }
  if (url.starts_with('[')) {
    const auto close = url.find(']');
    return close == std::string_view::npos ? std::string{} : std::string(url.substr(1, close - 1));
  }
  return std::string(url.substr(0, url.find(':')));
}

std::string ControllerInternalHost() {
  const char* configured = std::getenv("NAIM_CONTROLLER_INTERNAL_HOST");
  if (configured != nullptr && *configured != '\0' && !IsLoopbackHost(configured)) {
    return configured;
  }
  const char* controller_url = std::getenv("NAIM_HOSTD_CONTROLLER_URL");
  if (controller_url == nullptr || *controller_url == '\0') {
    return {};
  }
  std::string derived = HostFromUrl(controller_url);
  return IsLoopbackHost(derived) ? std::string{} : derived;
}

std::vector<std::string> DefaultComposeExtraHosts() {
  const std::string internal_host = ControllerInternalHost();
  const std::string controller_alias = internal_host.empty()
      ? "controller.internal:host-gateway"
      : "controller.internal:" + internal_host;
  return {
      "host.docker.internal:host-gateway",
      controller_alias,
  };
}

std::optional<int> IntEnvValue(
    const std::map<std::string, std::string>& environment,
    const std::string& key) {
  const auto it = environment.find(key);
  if (it == environment.end() || it->second.empty()) {
    return std::nullopt;
  }
  return std::stoi(it->second);
}

int InferApiPort(const DesiredState& state, const InstanceSpec& instance) {
  return IntEnvValue(instance.environment, "NAIM_INFERENCE_PORT").value_or(state.inference.api_port);
}

int InferGatewayPort(const DesiredState& state, const InstanceSpec& instance) {
  return IntEnvValue(instance.environment, "NAIM_GATEWAY_PORT").value_or(state.gateway.listen_port);
}

int WorkerRpcPort(const WorkerGroupMemberSpec* worker_group_member) {
  return worker_group_member != nullptr && worker_group_member->rpc_port > 0
             ? worker_group_member->rpc_port
             : 50052;
}

int ManagedLlamaRpcWorkerPort(
    const DesiredState& state,
    const InstanceSpec& instance,
    const WorkerGroupMemberSpec* worker_group_member) {
  if (UsesLlamaRpcRuntime(state) && instance.role == InstanceRole::Worker) {
    return StableLlamaRpcWorkerPort(state.plane_name, instance.name);
  }
  return WorkerRpcPort(worker_group_member);
}

bool IsManagedInferPublishedPort(
    const DesiredState& state,
    const InstanceSpec& instance,
    const PublishedPort& port) {
  if (instance.role != InstanceRole::Infer || port.host_port != port.container_port) {
    return false;
  }
  const int infer_api_port = InferApiPort(state, instance);
  const int infer_gateway_port = InferGatewayPort(state, instance);
  return port.host_port == infer_api_port || port.host_port == infer_gateway_port ||
         port.host_port == state.inference.api_port ||
         port.host_port == state.gateway.listen_port;
}

bool IsManagedLlamaRpcWorkerPublishedPort(
    const DesiredState& state,
    const InstanceSpec& instance,
    const WorkerGroupMemberSpec* worker_group_member,
    const PublishedPort& port) {
  if (!UsesLlamaRpcRuntime(state) || instance.role != InstanceRole::Worker ||
      port.host_port != port.container_port) {
    return false;
  }
  return port.host_port == ManagedLlamaRpcWorkerPort(state, instance, worker_group_member) ||
         port.host_port == 50052;
}

bool ContainsPublishedPort(
    const std::vector<PublishedPort>& ports,
    const PublishedPort& needle) {
  return std::find_if(
             ports.begin(),
             ports.end(),
             [&](const PublishedPort& port) {
               return port.host_ip == needle.host_ip &&
                      port.host_port == needle.host_port &&
                      port.container_port == needle.container_port;
             }) != ports.end();
}

void AppendUniquePublishedPort(
    std::vector<PublishedPort>* ports,
    const PublishedPort& port) {
  if (ports == nullptr || ContainsPublishedPort(*ports, port)) {
    return;
  }
  ports->push_back(port);
}

std::vector<std::string> LocalWorkerGpuDevices(const std::vector<InstanceSpec>& node_instances) {
  std::vector<std::string> gpu_devices;
  for (const auto& candidate : node_instances) {
    if (candidate.role != InstanceRole::Worker || !candidate.gpu_device.has_value() ||
        candidate.gpu_device->empty()) {
      continue;
    }
    if (std::find(gpu_devices.begin(), gpu_devices.end(), *candidate.gpu_device) !=
        gpu_devices.end()) {
      continue;
    }
    gpu_devices.push_back(*candidate.gpu_device);
  }
  return gpu_devices;
}

std::string JoinStrings(const std::vector<std::string>& values, std::string_view delimiter) {
  std::ostringstream joined;
  for (std::size_t index = 0; index < values.size(); ++index) {
    if (index > 0) {
      joined << delimiter;
    }
    joined << values[index];
  }
  return joined.str();
}

const DiskSpec& FindDiskByName(
    const std::vector<DiskSpec>& disks,
    const std::string& node_name,
    const std::string& disk_name) {
  const auto it = std::find_if(
      disks.begin(),
      disks.end(),
      [&](const DiskSpec& disk) {
        return disk.name == disk_name && disk.node_name == node_name;
      });
  if (it == disks.end()) {
    throw std::runtime_error("missing disk '" + disk_name + "' for node '" + node_name + "'");
  }
  return *it;
}

const WorkerGroupMemberSpec* FindWorkerGroupMember(
    const DesiredState& state,
    const std::string& instance_name) {
  const auto it = std::find_if(
      state.worker_group.members.begin(),
      state.worker_group.members.end(),
      [&](const WorkerGroupMemberSpec& member) { return member.name == instance_name; });
  if (it == state.worker_group.members.end()) {
    return nullptr;
  }
  return &*it;
}

ComposeService BuildComposeService(
    const InstanceSpec& instance,
    const std::vector<DiskSpec>& disks,
    const std::vector<InstanceSpec>& node_instances,
    const DesiredState& state) {
  ComposeService service;
  service.name = instance.name;
  service.image = instance.image;
  service.command = instance.command;
  service.memory_limit_mb = instance.memory_limit_mb;
  service.memory_swap_limit_mb = instance.memory_swap_limit_mb;
  service.extra_hosts = DefaultComposeExtraHosts();
  const bool use_llama_rpc = UsesLlamaRpcRuntime(state);
  const bool use_vllm = UsesVllmRuntime(state);
  if (use_vllm && instance.role == InstanceRole::Infer &&
      state.inference.tensor_parallel_size > 1) {
    service.shm_size = "1g";
  }
  for (const auto& dependency : instance.depends_on) {
    const auto dependency_it = std::find_if(
        node_instances.begin(),
        node_instances.end(),
        [&](const InstanceSpec& candidate) { return candidate.name == dependency; });
    if (dependency_it != node_instances.end()) {
      service.depends_on.push_back(dependency);
    }
  }
  service.environment = instance.environment;
  service.environment["NAIM_PLANE_NAME"] = state.plane_name;
  service.environment["NAIM_PLANE_PROTECTED"] = state.protected_plane ? "1" : "0";
  if (instance.role == InstanceRole::App) {
    const auto app_name_it = service.environment.find("NAIM_APP_NAME");
    if (app_name_it != service.environment.end() && !app_name_it->second.empty()) {
      service.network_aliases.push_back("app-" + app_name_it->second);
    }
  }
  if (use_llama_rpc && instance.role == InstanceRole::Worker) {
    const auto* worker_group_member = FindWorkerGroupMember(state, instance.name);
    const int rpc_port = ManagedLlamaRpcWorkerPort(state, instance, worker_group_member);
    service.environment["NAIM_WORKER_RPC_PORT"] = std::to_string(rpc_port);
    service.environment["NAIM_WORKER_RPC_HOST"] = "0.0.0.0";
    service.environment["NAIM_WORKER_RPC_ENDPOINT"] =
        instance.name + ":" + std::to_string(rpc_port);
    AppendUniquePublishedPort(
        &service.published_ports,
        PublishedPort{"0.0.0.0", rpc_port, rpc_port});
  }
  if (instance.role == InstanceRole::Browsing) {
    service.security_opts.push_back("no-new-privileges:true");
  }
  service.labels = instance.labels;
  if (instance.role == InstanceRole::Infer) {
    service.labels["io.naim.runtime-config-sha256"] = ComputeSha256Hex(
        RenderInferRuntimeConfigJsonForInstance(state, instance.name));
  }
  const auto* worker_group_member =
      instance.role == InstanceRole::Worker ? FindWorkerGroupMember(state, instance.name) : nullptr;
  for (const auto& port : instance.published_ports) {
    if (IsManagedInferPublishedPort(state, instance, port) ||
        IsManagedLlamaRpcWorkerPublishedPort(state, instance, worker_group_member, port)) {
      continue;
    }
    AppendUniquePublishedPort(&service.published_ports, port);
  }
  if (instance.role == InstanceRole::Infer ||
      instance.role == InstanceRole::Worker)
    service.gpu_backend = state.inference.gpu_backend;
  service.gpu_device = instance.gpu_device;
  if ((use_llama_rpc || use_vllm) && instance.role == InstanceRole::Infer) {
    service.gpu_devices = LocalWorkerGpuDevices(node_instances);
    if (!service.gpu_device.has_value() && !service.gpu_devices.empty()) {
      service.gpu_device = service.gpu_devices.front();
    }
  }
  if (!service.gpu_device.has_value() && instance.role == InstanceRole::Infer &&
      !use_llama_rpc) {
    const auto local_gpu_worker = std::find_if(
        node_instances.begin(),
        node_instances.end(),
        [&](const InstanceSpec& candidate) {
          return candidate.role == InstanceRole::Worker &&
                 candidate.gpu_device.has_value();
        });
    if (local_gpu_worker != node_instances.end()) {
      service.gpu_device = local_gpu_worker->gpu_device;
    }
  }
  const bool vulkan = service.gpu_backend == "vulkan";
  const auto selected_devices =
      service.gpu_devices.empty() && service.gpu_device
          ? std::vector<std::string>{*service.gpu_device}
          : service.gpu_devices;
  const bool drm = vulkan && !selected_devices.empty() &&
                   std::all_of(selected_devices.begin(), selected_devices.end(),
                               [](const auto& device) {
                                 return device.starts_with("/dev/dri/renderD");
                               });
  if (service.gpu_device.has_value()) {
    service.environment["NAIM_GPU_DEVICE"] = *service.gpu_device;
    if (vulkan) {
      service.environment["NAIM_GPU_BACKEND"] = "vulkan";
      if (instance.role == InstanceRole::Worker)
        service.environment["NAIM_WORKER_RPC_DEVICE"] = "Vulkan0";
    }
    service.use_nvidia_runtime =
        service.gpu_backend == "cuda" || (vulkan && !drm);
    if (service.use_nvidia_runtime) {
      service.environment["NVIDIA_DRIVER_CAPABILITIES"] =
          vulkan ? "compute,utility,graphics" : "compute,utility";
      if (vulkan) {
        // NVIDIA supports its EGL ICD for compute without an X11 display.
        service.environment["VK_DRIVER_FILES"] =
            "/runtime/vulkan/nvidia-headless-icd.json";
      }
      service.environment["NVIDIA_VISIBLE_DEVICES"] =
          service.gpu_devices.empty() ? *service.gpu_device
                                      : JoinStrings(service.gpu_devices, ",");
    } else if (service.gpu_backend == "rocm") {
      service.environment["ROCR_VISIBLE_DEVICES"] =
          service.gpu_devices.empty() ? *service.gpu_device
                                      : JoinStrings(service.gpu_devices, ",");
    }
  } else if ((use_llama_rpc || use_vllm) &&
             instance.role == InstanceRole::Infer && !vulkan) {
    service.use_nvidia_runtime = service.gpu_backend == "cuda";
    if (service.use_nvidia_runtime) {
      service.environment["NVIDIA_VISIBLE_DEVICES"] = "none";
      service.environment["NVIDIA_DRIVER_CAPABILITIES"] = "compute,utility";
    }
  }
  service.security_opts.push_back(
      service.use_nvidia_runtime ? "apparmor=naim-gpu-runtime"
                                 : "apparmor=naim-container-runtime");
  if (instance.role == InstanceRole::Infer) {
    service.healthcheck =
        "CMD-SHELL /runtime/infer/inferctl.sh probe-url "
        "http://127.0.0.1:$${NAIM_GATEWAY_PORT:-80}/health || "
        "/runtime/infer/inferctl.sh probe-url "
        "http://127.0.0.1:$${NAIM_INFERENCE_PORT:-8000}/health";
    service.healthcheck_interval_sec =
        std::max(1, state.inference.inference_healthcheck_interval_sec);
    service.healthcheck_retries =
        std::max(1, state.inference.inference_healthcheck_retries);
  } else if (instance.role == InstanceRole::App) {
    service.healthcheck =
        "CMD-SHELL curl -fsS http://127.0.0.1:$${PORT:-8080}/health >/dev/null";
  } else if (instance.role == InstanceRole::VoiceModule) {
    service.healthcheck =
        "CMD-SHELL curl -fsS http://127.0.0.1:$${NAIM_VOICE_MODULE_PORT:-18140}/health >/dev/null";
  } else if (instance.role == InstanceRole::VoiceMaker) {
    service.healthcheck =
        "CMD-SHELL curl -fsS http://127.0.0.1:$${NAIM_VOICE_MAKER_PORT:-18150}/health >/dev/null";
  } else {
    service.healthcheck = "CMD-SHELL test -f /tmp/naim-ready";
  }
  if (instance.role == InstanceRole::Infer) {
    const int infer_api_port = InferApiPort(state, instance);
    const int infer_gateway_port = InferGatewayPort(state, instance);
    AppendUniquePublishedPort(
        &service.published_ports,
        PublishedPort{"127.0.0.1", infer_api_port, infer_api_port});
    AppendUniquePublishedPort(
        &service.published_ports,
        PublishedPort{"127.0.0.1", infer_gateway_port, infer_gateway_port});
  }

  if (!instance.shared_disk_name.empty()) {
    const auto& shared_disk =
        FindDiskByName(disks, instance.node_name, instance.shared_disk_name);
    service.volumes.push_back(
        ComposeVolume{shared_disk.host_path, shared_disk.container_path, false});
  }
  if (!instance.private_disk_name.empty()) {
    const auto& private_disk =
        FindDiskByName(disks, instance.node_name, instance.private_disk_name);
    service.volumes.push_back(
        ComposeVolume{private_disk.host_path, private_disk.container_path, false});
  }
  if (const auto direct_model_cache = BuildDirectModelCacheVolume(state, instance);
      direct_model_cache.has_value()) {
    service.volumes.push_back(*direct_model_cache);
  }
  for (const auto& model_mount : instance.app_model_mounts) {
    if (!model_mount.host_path.empty() && !model_mount.mount_path.empty()) {
      service.volumes.push_back(
          ComposeVolume{model_mount.host_path, model_mount.mount_path, true});
    }
  }

  return service;
}

}  // namespace

std::vector<NodeComposePlan> BuildNodeComposePlans(const DesiredState& state) {
  std::vector<NodeComposePlan> plans;
  plans.reserve(state.nodes.size());

  for (const auto& node : state.nodes) {
    NodeComposePlan plan;
    plan.plane_name = state.plane_name;
    plan.node_name = node.name;
    std::vector<InstanceSpec> node_instances;

    for (const auto& disk : state.disks) {
      if (disk.node_name == node.name) {
        plan.disks.push_back(disk);
      }
    }

    for (const auto& instance : state.instances) {
      if (instance.node_name == node.name) {
        node_instances.push_back(instance);
      }
    }

    for (const auto& instance : node_instances) {
      plan.services.push_back(BuildComposeService(instance, state.disks, node_instances, state));
    }

    plans.push_back(std::move(plan));
  }

  return plans;
}

std::optional<NodeComposePlan> FindNodeComposePlan(
    const DesiredState& state,
    const std::string& node_name) {
  const auto plans = BuildNodeComposePlans(state);
  const auto it = std::find_if(
      plans.begin(),
      plans.end(),
      [&](const NodeComposePlan& plan) { return plan.node_name == node_name; });
  if (it == plans.end()) {
    return std::nullopt;
  }
  return *it;
}

std::string ToString(InstanceRole role) {
  switch (role) {
    case InstanceRole::Infer:
      return "infer";
    case InstanceRole::Worker:
      return "worker";
    case InstanceRole::App:
      return "app";
    case InstanceRole::Skills:
      return "skills";
    case InstanceRole::Browsing:
      return "webgateway";
    case InstanceRole::Interaction:
      return "interaction";
    case InstanceRole::VoiceModule:
      return "voice-module";
    case InstanceRole::VoiceMaker:
      return "voice-maker";
  }
  return "unknown";
}

std::string ToString(DiskKind kind) {
  switch (kind) {
    case DiskKind::PlaneShared:
      return "plane-shared";
    case DiskKind::InferPrivate:
      return "infer-private";
    case DiskKind::WorkerPrivate:
      return "worker-private";
    case DiskKind::AppPrivate:
      return "app-private";
    case DiskKind::SkillsPrivate:
      return "skills-private";
    case DiskKind::BrowsingPrivate:
      return "webgateway-private";
    case DiskKind::InteractionPrivate:
      return "interaction-private";
    case DiskKind::VoiceModulePrivate:
      return "voice-module-private";
    case DiskKind::VoiceMakerPrivate:
      return "voice-maker-private";
  }
  return "unknown";
}

std::string ToString(GpuShareMode mode) {
  switch (mode) {
    case GpuShareMode::Exclusive:
      return "exclusive";
    case GpuShareMode::Shared:
      return "shared";
    case GpuShareMode::BestEffort:
      return "best-effort";
  }
  return "unknown";
}

GpuShareMode ParseGpuShareMode(const std::string& value) {
  if (value == "exclusive") {
    return GpuShareMode::Exclusive;
  }
  if (value == "shared") {
    return GpuShareMode::Shared;
  }
  if (value == "best-effort") {
    return GpuShareMode::BestEffort;
  }
  throw std::runtime_error("unknown gpu share mode '" + value + "'");
}

std::string ToString(PlacementMode mode) {
  switch (mode) {
    case PlacementMode::Manual:
      return "manual";
    case PlacementMode::Auto:
      return "auto";
    case PlacementMode::Movable:
      return "movable";
  }
  return "unknown";
}

PlacementMode ParsePlacementMode(const std::string& value) {
  if (value == "manual") {
    return PlacementMode::Manual;
  }
  if (value == "auto") {
    return PlacementMode::Auto;
  }
  if (value == "movable") {
    return PlacementMode::Movable;
  }
  throw std::runtime_error("unknown placement mode '" + value + "'");
}

std::string ToString(PlaneMode mode) {
  switch (mode) {
    case PlaneMode::Compute:
      return "compute";
    case PlaneMode::Llm:
      return "llm";
  }
  return "compute";
}

PlaneMode ParsePlaneMode(const std::string& value) {
  if (value == "compute" || value.empty()) {
    return PlaneMode::Compute;
  }
  if (value == "llm") {
    return PlaneMode::Llm;
  }
  throw std::runtime_error("unknown plane mode '" + value + "'");
}

std::string ToString(HostExecutionMode mode) {
  switch (mode) {
    case HostExecutionMode::InferOnly:
      return "infer-only";
    case HostExecutionMode::WorkerOnly:
      return "worker-only";
    case HostExecutionMode::Mixed:
      return "mixed";
  }
  return "mixed";
}

HostExecutionMode ParseHostExecutionMode(const std::string& value) {
  if (value == "infer-only") {
    return HostExecutionMode::InferOnly;
  }
  if (value == "worker-only") {
    return HostExecutionMode::WorkerOnly;
  }
  if (value == "mixed" || value.empty()) {
    return HostExecutionMode::Mixed;
  }
  throw std::runtime_error("unknown host execution mode '" + value + "'");
}

}  // namespace naim
