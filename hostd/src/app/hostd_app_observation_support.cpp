#include "naim/host/app/hostd_app_observation_support.h"

#include <chrono>
#include <filesystem>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_host_state_restore_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_runtime_http_proxy.h"
#include "naim/host/app/hostd_skill_runner_cgroup_supervisor.h"

namespace naim::hostd {

HostdAppObservationSupport::HostdAppObservationSupport()
    : path_support_(),
      display_support_(path_support_),
      reporting_support_() {}

void HostdAppObservationSupport::ShowLocalState(
    const std::string& node_name,
    const std::string& state_root) const {
  display_support_.ShowLocalState(node_name, state_root);
}

void HostdAppObservationSupport::ShowRuntimeStatus(
    const std::string& node_name,
    const std::string& state_root) const {
  display_support_.ShowRuntimeStatus(node_name, state_root);
}

naim::HostObservation HostdAppObservationSupport::BuildObservedStateSnapshot(
    const std::string& node_name,
    const std::string& storage_root,
    const std::string& state_root,
    naim::HostObservationStatus status,
    const std::string& status_message,
    const std::optional<int>& assignment_id) const {
  return reporting_support_.BuildObservedStateSnapshot(
      node_name,
      storage_root,
      state_root,
      status,
      status_message,
      assignment_id);
}

naim::HostTelemetryFrame HostdAppObservationSupport::BuildTelemetryFrame(
    const std::string& node_name,
    const std::string& storage_root,
    const std::string& state_root,
    const int interval_ms,
    const int ttl_ms,
    const bool include_slow_lane) const {
  return reporting_support_.BuildTelemetryFrame(
      node_name,
      storage_root,
      state_root,
      interval_ms,
      ttl_ms,
      include_slow_lane);
}

void HostdAppObservationSupport::AppendHostdEvent(
    HostdBackend& backend,
    const std::string& category,
    const std::string& event_type,
    const std::string& message,
    const nlohmann::json& payload,
    const std::string& plane_name,
    const std::string& node_name,
    const std::string& worker_name,
    const std::optional<int>& assignment_id,
    const std::optional<int>& rollout_action_id,
    const std::string& severity) const {
  reporting_support_.AppendHostdEvent(
      backend,
      category,
      event_type,
      message,
      payload,
      plane_name,
      node_name,
      worker_name,
      assignment_id,
      rollout_action_id,
      severity);
}

nlohmann::json HostdAppObservationSupport::RestoreHostState(
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const HostStateRestorePhase phase,
    HostdBackend* backend) const {
  const HostdLocalStatePathSupport local_paths;
  const HostdLocalStateRepository local_states(local_paths);
  const HostdCommandSupport commands;
  const HostdFileSupport files;
  const HostdDiskRuntimeSupport disks(commands, path_support_, files);
  const HostdPeerImageSupport peer_images(commands);
  const HostdComposeRuntimeSupport compose(commands, peer_images);
  return HostdHostStateRestoreSupport(local_states, disks, compose, commands)
      .Restore(node_name, storage_root, runtime_root, state_root, phase, backend);
}

std::vector<std::string> HostdAppObservationSupport::SuperviseSkillRunnerCgroups(
    const std::string& node_name, const std::string& state_root) const {
  const HostdLocalStatePathSupport local_paths;
  const HostdLocalStateRepository local_states(local_paths);
  const auto targets = HostdSkillRunnerCgroupSupervisor::Targets(
      local_states.LoadAllLocalAppliedStates(state_root, node_name), node_name);
  if (targets.empty()) return {};
  const HostdCommandSupport commands;
  const HostdPeerImageSupport peer_images(commands);
  const HostdComposeRuntimeSupport compose(commands, peer_images);
  SkillRunnerCgroupProbe probe;
  probe.started_at = [&](const std::string& container) -> std::optional<std::string> {
    int status = 0;
    const auto output = commands.Trim(commands.RunCommandCapture(
        commands.ResolvedDockerCommand() + " container inspect --format " +
            commands.ShellQuote("{{.State.Running}} {{.State.StartedAt}}") + " " +
            commands.ShellQuote(container) + " 2>/dev/null",
        &status));
    if (status != 0 || !output.starts_with("true ")) return std::nullopt;
    return output.substr(5);
  };
  probe.cgroup_ready = [](int host_port) -> std::optional<bool> {
    try {
      const auto response = HostdRuntimeHttpProxy("").Send(
          "127.0.0.1", host_port, "GET", "/v1/health", "", {},
          HostdRuntimeProxyPolicy::SkillRunner);
      const auto health = nlohmann::json::parse(response.body, nullptr, false);
      if (response.status_code != 200 || !health.is_object() || !health.contains("cgroup") ||
          !health.at("cgroup").is_boolean()) {
        return std::nullopt;
      }
      return health.at("cgroup").get<bool>();
    } catch (const std::exception&) {
      return std::nullopt;
    }
  };
  probe.delegate = [&](const std::string& container) {
    return compose.DelegateSkillRunnerCgroup(container);
  };
  probe.now_seconds = [] {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  };
  return HostdSkillRunnerCgroupSupervisor::Supervise(
      targets, std::filesystem::path(state_root) / "skill-runner-cgroups.json", probe);
}

}  // namespace naim::hostd
