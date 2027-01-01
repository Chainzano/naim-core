#include "naim/host/app/hostd_runtime_telemetry_support.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_model_status_admission.h"
#include "naim/host/app/hostd_system_telemetry_collector.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

namespace fs = std::filesystem;

namespace {

const HostdLocalStatePathSupport& LocalStatePathSupport() {
  static const HostdLocalStatePathSupport path_support;
  return path_support;
}

const HostdLocalStateRepository& LocalStateRepository() {
  static const HostdLocalStateRepository repository(LocalStatePathSupport());
  return repository;
}

}  // namespace

std::vector<naim::RuntimeProcessStatus> HostdRuntimeTelemetrySupport::LoadLocalInstanceRuntimeStatuses(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name) const {
  std::vector<naim::RuntimeProcessStatus> result;
  const auto local_states = plane_name.has_value()
                                ? [&]() {
                                    std::vector<naim::DesiredState> states;
                                    const auto state = LocalStateRepository().LoadLocalAppliedState(
                                        state_root,
                                        node_name,
                                        plane_name);
                                    if (state.has_value()) {
                                      states.push_back(*state);
                                    }
                                    return states;
                                  }()
                                : LocalStateRepository().LoadAllLocalAppliedStates(
                                      state_root,
                                      node_name);
  for (const auto& local_state : local_states) {
    for (auto instance : local_state.instances) {
      instance.plane_name = local_state.plane_name;
      if (instance.node_name != node_name) {
        continue;
      }
      const auto status_path = WorkerRuntimeStatusPathForInstance(local_state, instance);
      const auto infer_status_path =
          instance.role == naim::InstanceRole::Infer
              ? path_support_.InferRuntimeStatusPathForInstance(local_state, instance)
              : std::nullopt;
      const auto selected_path =
          infer_status_path.has_value() ? infer_status_path : status_path;
      if (!selected_path.has_value() || !fs::exists(*selected_path)) {
        if (const auto container_status = BuildContainerRuntimeStatusForInstance(instance);
            container_status.has_value()) {
          result.push_back(*container_status);
        }
        continue;
      }
      const bool model = instance.role == InstanceRole::Infer || instance.role == InstanceRole::Worker;
      const auto status = model ? HostdModelStatusAdmission{}.Load(*selected_path) :
          naim::LoadRuntimeStatusJson(*selected_path);
      if (!status.has_value()) {
        continue;
      }
      result.push_back(ToProcessStatus(HostdModelStatusAdmission{}.Admit(*status, local_state, instance), instance));
    }
  }
  return result;
}

std::vector<std::string> HostdRuntimeTelemetrySupport::ParseTaggedCsv(
    const std::string& text,
    const std::string& key) const {
  const auto value = ParseTaggedValue(text, key);
  if (!value.has_value()) {
    return {};
  }
  std::vector<std::string> items;
  std::stringstream stream(*value);
  std::string item;
  while (std::getline(stream, item, ',')) {
    item = command_support_.Trim(item);
    if (!item.empty()) {
      items.push_back(item);
    }
  }
  return items;
}

HostdServiceProcessSnapshot HostdRuntimeTelemetrySupport::CaptureServiceHostPids(
    const std::vector<std::string>& service_names,
    const std::string& state_root, const std::string& node_name,
    const std::string& plane_name) const {
  HostdServiceProcessSnapshot result;
  result.plane_name = plane_name;
  result.node_name = node_name;
  const auto state = LocalStateRepository().LoadLocalAppliedState(
      state_root, node_name, plane_name);
  for (const auto& service_name : service_names) {
    std::optional<InstanceRole> role;
    if (state.has_value() && state->plane_name == plane_name) {
      const auto found = std::find_if(
          state->instances.begin(), state->instances.end(), [&](const auto& value) {
            return value.name == service_name && value.node_name == node_name;
          });
      if (found != state->instances.end()) role = found->role;
    }
    result.roles.emplace(service_name, role);
    // A retry with no prior role may verify scoped absence later, but must not
    // guess which existing service owns a model child or capture a foreign PID.
    if (!role.has_value()) continue;
    std::optional<int> pid;
    if (*role == InstanceRole::VoiceMaker) {
      const auto model = ResolveManagedModelContainerId(service_name, plane_name, node_name);
      if (model.has_value()) pid = ResolveContainerHostPid(*model);
    } else {
      pid = ResolveServiceHostPid(service_name, plane_name, node_name);
    }
    if (pid.has_value()) result.pids.emplace(service_name, *pid);
  }
  return result;
}

bool HostdRuntimeTelemetrySupport::VerifyEvictionAssignment(
    const naim::DesiredState& local_state,
    const std::string& node_name,
    const std::string& state_root,
    const std::string& status_message,
    const HostdServiceProcessSnapshot& victim_host_pids) const {
  if (victim_host_pids.plane_name != local_state.plane_name ||
      victim_host_pids.node_name != node_name) {
    return false;
  }
  const auto victim_names = ParseTaggedCsv(status_message, "victims");
  const auto target_gpu = ParseTaggedValue(status_message, "target_gpu");
  const int required_memory_cap_mb =
      ParseTaggedValue(status_message, "required_memory_cap_mb").has_value()
          ? std::stoi(*ParseTaggedValue(status_message, "required_memory_cap_mb"))
          : 0;
  constexpr int kReserveMemoryMb = 1024;
  constexpr int kStableSamples = 3;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  int stable_samples = 0;
  const HostdSystemTelemetryCollector system_telemetry_collector;

  while (std::chrono::steady_clock::now() < deadline) {
    bool victims_gone = true;
    for (const auto& victim_name : victim_names) {
      const auto role = victim_host_pids.roles.find(victim_name);
      if (role == victim_host_pids.roles.end()) return false;
      const bool check_model = !role->second.has_value() || *role->second == InstanceRole::VoiceMaker;
      if (!IsContainerAbsentForService(victim_name, local_state.plane_name, node_name, check_model)) {
        victims_gone = false;
        break;
      }
    }

    auto instance_statuses = LoadLocalInstanceRuntimeStatuses(state_root, node_name);
    ResolveInstanceHostPids(&instance_statuses);
    const auto telemetry =
        system_telemetry_collector.CollectGpuTelemetry(local_state, node_name, instance_statuses);

    bool victims_released_gpu = true;
    bool memory_ready = target_gpu.has_value() ? false : true;
    for (const auto& device : telemetry.devices) {
      if (target_gpu.has_value() && device.gpu_device == *target_gpu) {
        const auto free = device.FreeMemoryBudgetMb();
        memory_ready = free && *free >= required_memory_cap_mb + kReserveMemoryMb;
      }
      for (const auto& process : device.processes) {
        if (std::find(victim_names.begin(), victim_names.end(), process.instance_name) !=
            victim_names.end()) {
          victims_released_gpu = false;
        }
        for (const auto& [victim_name, victim_pid] : victim_host_pids.pids) {
          (void)victim_name;
          if (process.pid == victim_pid) {
            victims_released_gpu = false;
          }
        }
      }
    }

    if (victims_gone && victims_released_gpu && memory_ready) {
      ++stable_samples;
      if (stable_samples >= kStableSamples) {
        return true;
      }
    } else {
      stable_samples = 0;
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }

  return false;
}

void HostdRuntimeTelemetrySupport::ResolveInstanceHostPids(
    std::vector<naim::RuntimeProcessStatus>* statuses) const {
  if (statuses == nullptr) {
    return;
  }
  for (auto& status : *statuses) {
    const auto host_pid = ResolveServiceHostPidCached(
        status.instance_name, status.plane_name, status.node_name,
        status.instance_role == "voice-maker");
    if (host_pid.has_value()) {
      status.runtime_pid = *host_pid;
      status.engine_pid = *host_pid;
    }
  }
}

std::optional<std::string> HostdRuntimeTelemetrySupport::WorkerRuntimeStatusPathForInstance(
    const naim::DesiredState& state,
    const naim::InstanceSpec& instance) const {
  if (instance.role != naim::InstanceRole::Worker &&
      instance.role != naim::InstanceRole::Skills &&
      instance.role != naim::InstanceRole::Browsing &&
      instance.role != naim::InstanceRole::VoiceModule &&
      instance.role != naim::InstanceRole::Interaction &&
      instance.role != naim::InstanceRole::Office) {
    return std::nullopt;
  }
  for (const auto& disk : state.disks) {
    const bool matching_disk_kind =
        (instance.role == naim::InstanceRole::Worker &&
         disk.kind == naim::DiskKind::WorkerPrivate) ||
        (instance.role == naim::InstanceRole::Skills &&
         disk.kind == naim::DiskKind::SkillsPrivate) ||
        (instance.role == naim::InstanceRole::Browsing &&
         disk.kind == naim::DiskKind::BrowsingPrivate) ||
        (instance.role == naim::InstanceRole::VoiceModule &&
         disk.kind == naim::DiskKind::VoiceModulePrivate) ||
        (instance.role == naim::InstanceRole::Interaction &&
         disk.kind == naim::DiskKind::InteractionPrivate) ||
        (instance.role == naim::InstanceRole::Office &&
         disk.kind == naim::DiskKind::OfficePrivate);
    if (matching_disk_kind && disk.owner_name == instance.name &&
        disk.node_name == instance.node_name) {
      return (fs::path(disk.host_path) /
              (instance.role == naim::InstanceRole::Skills
                   ? "skills-runtime-status.json"
                   : instance.role == naim::InstanceRole::Browsing
                         ? "webgateway-runtime-status.json"
                   : instance.role == naim::InstanceRole::VoiceModule
                         ? "voice-module-runtime-status.json"
                   : instance.role == naim::InstanceRole::Interaction
                         ? "interaction-runtime-status.json"
                   : instance.role == naim::InstanceRole::Office
                         ? "office-runtime-status.json"
                   : "worker-runtime-status.json"))
          .string();
    }
  }
  return std::nullopt;
}

naim::RuntimeProcessStatus HostdRuntimeTelemetrySupport::ToProcessStatus(
    naim::RuntimeStatus status,
    const naim::InstanceSpec& instance) const {
  status.instance_name = instance.name;
  status.instance_role = naim::ToString(instance.role);
  status.node_name = instance.node_name;
  status.plane_name = instance.plane_name;
  if (status.gpu_device.empty() && instance.gpu_device.has_value()) {
    status.gpu_device = *instance.gpu_device;
  }
  naim::RuntimeProcessStatus process;
  process.instance_name = status.instance_name;
  process.instance_role = status.instance_role;
  process.node_name = status.node_name;
  process.model_path = status.model_path.empty() ? status.cached_local_model_path : status.model_path;
  process.gpu_device = status.gpu_device;
  process.runtime_phase = status.runtime_phase;
  process.started_at = status.started_at;
  process.last_activity_at = status.last_activity_at;
  process.runtime_pid = status.runtime_pid;
  process.engine_pid = status.engine_pid;
  process.ready = status.ready || status.launch_ready || status.inference_ready;
  process.plane_name = status.plane_name;
  process.status_reason = status.status_reason;
  process.failure_detail = status.failure_detail;
  process.office = status.office;
  if (instance.role == naim::InstanceRole::Infer && status.replica_health_managed) {
    process.replica_health = naim::ReplicaHealthStatus{
        .expected = status.replica_groups_expected,
        .ready = status.replica_groups_ready,
        .degraded = status.replica_groups_degraded,
        .active_model_ready = status.active_model_ready,
        .gateway_ready = status.gateway_ready,
        .inference_ready = status.inference_ready,
        .launch_ready = status.launch_ready,
        .observed_at_unix_ms = status.replica_health_unix_ms,
    };
  }
  return process;
}

std::optional<naim::RuntimeProcessStatus>
HostdRuntimeTelemetrySupport::BuildContainerRuntimeStatusForInstance(
    const naim::InstanceSpec& instance) const {
  if (instance.role != naim::InstanceRole::VoiceModule &&
      instance.role != naim::InstanceRole::VoiceMaker &&
      instance.role != naim::InstanceRole::SkillRunner) {
    return std::nullopt;
  }
  const auto host_pid = ResolveServiceHostPidCached(
      instance.name, instance.plane_name, instance.node_name,
      instance.role == naim::InstanceRole::VoiceMaker);
  if (!host_pid.has_value()) {
    return std::nullopt;
  }
  naim::RuntimeStatus status;
  status.instance_name = instance.name;
  status.instance_role = naim::ToString(instance.role);
  status.node_name = instance.node_name;
  status.plane_name = instance.plane_name;
  status.runtime_phase = "running";
  status.runtime_backend = "container";
  status.ready = true;
  status.launch_ready = true;
  status.inference_ready = true;
  status.active_model_ready = true;
  status.runtime_pid = *host_pid;
  status.engine_pid = *host_pid;
  return ToProcessStatus(std::move(status), instance);
}

std::optional<std::string> HostdRuntimeTelemetrySupport::ParseTaggedValue(
    const std::string& text,
    const std::string& key) const {
  const std::string needle = key + "=";
  const std::size_t begin = text.find(needle);
  if (begin == std::string::npos) {
    return std::nullopt;
  }
  std::size_t end = text.find(' ', begin + needle.size());
  if (end == std::string::npos) {
    end = text.size();
  }
  return text.substr(begin + needle.size(), end - (begin + needle.size()));
}

std::vector<std::string> HostdRuntimeTelemetrySupport::SplitCsvRow(
    const std::string& line) const {
  std::vector<std::string> result;
  std::stringstream stream(line);
  std::string current;
  while (std::getline(stream, current, ',')) {
    result.push_back(command_support_.Trim(current));
  }
  return result;
}

std::optional<std::string> HostdRuntimeTelemetrySupport::ResolveComposeContainerIdForService(
    const std::string& service_name, const std::string& plane_name,
    const std::string& node_name) const {
  if (plane_name.empty() || node_name.empty()) return std::nullopt;
  const std::string output = command_support_.RunCommandCapture(
      command_support_.ResolvedDockerCommand() +
      " ps --filter " + command_support_.ShellQuote("label=com.docker.compose.project=naim-" + plane_name + "-" + node_name) +
      " --filter " + command_support_.ShellQuote("label=com.docker.compose.service=" + service_name) +
      " --format '{{.ID}}' 2>/dev/null");
  std::istringstream input(output);
  std::optional<std::string> selected;
  std::string container_id;
  while (std::getline(input, container_id)) {
    container_id = command_support_.Trim(container_id);
    if (!container_id.empty()) {
      if (selected.has_value()) throw std::runtime_error("Ambiguous scoped Compose service identity");
      selected = container_id;
    }
  }
  return selected;
}

std::optional<std::string> HostdRuntimeTelemetrySupport::ResolveManagedModelContainerId(
    const std::string& service_name, const std::string& plane_name,
    const std::string& node_name) const {
  if (plane_name.empty() || node_name.empty()) return std::nullopt;
  const auto output = command_support_.RunCommandCapture(
      command_support_.ResolvedDockerCommand() + " ps --filter " +
      command_support_.ShellQuote("label=com.docker.compose.project=naim-" + plane_name + "-" + node_name) +
      " --filter " + command_support_.ShellQuote("label=com.docker.compose.service=" + service_name + "-model") +
      " --filter " + command_support_.ShellQuote("label=io.naim.parent-instance=" + service_name) +
      " --filter label=io.naim.voice-maker-component=model --format '{{.ID}}' 2>/dev/null");
  std::istringstream input(output);
  std::optional<std::string> selected;
  std::string identifier;
  while (std::getline(input, identifier)) {
    identifier = command_support_.Trim(identifier);
    if (!identifier.empty()) {
      if (selected.has_value()) throw std::runtime_error("Ambiguous managed model identity");
      selected = identifier;
    }
  }
  return selected;
}

std::optional<int> HostdRuntimeTelemetrySupport::ResolveServiceHostPid(
    const std::string& service_name, const std::string& plane_name,
    const std::string& node_name, bool managed_voice) const {
  std::optional<std::string> container_id;
  if (managed_voice) {
    container_id = ResolveManagedModelContainerId(service_name, plane_name, node_name);
    if (!container_id.has_value() ||
        !ResolveComposeContainerIdForService(service_name, plane_name, node_name).has_value()) {
      return std::nullopt;
    }
  } else {
    container_id = ResolveComposeContainerIdForService(service_name, plane_name, node_name);
  }
  return container_id.has_value() ? ResolveContainerHostPid(*container_id) : std::nullopt;
}

std::optional<int> HostdRuntimeTelemetrySupport::ResolveContainerHostPid(
    const std::string& container_id) const {
  const std::string output = command_support_.RunCommandCapture(
      command_support_.ResolvedDockerCommand() + " top " + command_support_.ShellQuote(container_id) +
      " -eo pid,comm,args 2>/dev/null");
  std::istringstream input(output);
  std::string line;
  bool first = true;
  std::optional<int> fallback_pid;
  while (std::getline(input, line)) {
    if (first) {
      first = false;
      continue;
    }
    line = command_support_.Trim(line);
    if (line.empty()) {
      continue;
    }
    std::istringstream row(line);
    int pid = 0;
    std::string comm;
    row >> pid >> comm;
    std::string args;
    std::getline(row, args);
    args = command_support_.Trim(args);
    if (pid <= 0) {
      continue;
    }
    if (args.find("naim-workerd") != std::string::npos ||
        args.find("naim-inferctl") != std::string::npos) {
      return pid;
    }
    if (comm != "tini" && comm != "bash" && comm != "sh" && !fallback_pid.has_value()) {
      fallback_pid = pid;
    }
  }
  return fallback_pid;
}

std::optional<int> HostdRuntimeTelemetrySupport::ResolveServiceHostPidCached(
    const std::string& service_name, const std::string& plane_name,
    const std::string& node_name, bool managed_voice) const {
  const auto cache_key = plane_name + '\0' + node_name + '\0' + service_name +
      (managed_voice ? "/model" : "/service");
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(host_pid_cache_mutex_);
    const auto cached = host_pid_cache_.find(cache_key);
    if (cached != host_pid_cache_.end() && cached->second.expires_at > now) {
      return cached->second.pid;
    }
  }

  const auto pid = ResolveServiceHostPid(service_name, plane_name, node_name, managed_voice);
  constexpr auto kResolvedHostPidCacheTtl = std::chrono::seconds(30);
  constexpr auto kMissingHostPidCacheTtl = std::chrono::seconds(5);
  const auto refreshed_at = std::chrono::steady_clock::now();
  const auto cache_ttl = pid.has_value() ? kResolvedHostPidCacheTtl : kMissingHostPidCacheTtl;
  {
    std::lock_guard lock(host_pid_cache_mutex_);
    host_pid_cache_.insert_or_assign(
        cache_key, CachedHostPid{pid, refreshed_at + cache_ttl});
    if (host_pid_cache_.size() > 256) {
      std::erase_if(host_pid_cache_, [refreshed_at](const auto& item) {
        return item.second.expires_at <= refreshed_at;
      });
      while (host_pid_cache_.size() > 256) {
        const auto oldest = std::min_element(
            host_pid_cache_.begin(), host_pid_cache_.end(),
            [](const auto& left, const auto& right) {
              return left.second.expires_at < right.second.expires_at;
            });
        host_pid_cache_.erase(oldest);
      }
    }
  }
  return pid;
}

bool HostdRuntimeTelemetrySupport::IsContainerAbsentForService(
    const std::string& service_name, const std::string& plane_name,
    const std::string& node_name, bool check_model) const {
  return !ResolveComposeContainerIdForService(service_name, plane_name, node_name).has_value() &&
      (!check_model || !ResolveManagedModelContainerId(service_name, plane_name, node_name).has_value());
}

}  // namespace naim::hostd
