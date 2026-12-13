#include "app/hostd_host_state_restore_support.h"

#include <chrono>
#include <ctime>
#include <exception>
#include <iostream>
#include <sstream>

namespace naim::hostd {

HostdHostStateRestoreSupport::HostdHostStateRestoreSupport(
    const HostdLocalStateRepository& local_state_repository,
    const HostdDiskRuntimeSupport& disk_runtime_support,
    const HostdComposeRuntimeSupport& compose_runtime_support,
    const HostdCommandSupport& command_support)
    : local_state_repository_(local_state_repository),
      disk_runtime_support_(disk_runtime_support),
      compose_runtime_support_(compose_runtime_support),
      command_support_(command_support) {}

std::optional<HostStateRestorePhase> HostdHostStateRestoreSupport::ParsePhase(
    const std::string& value) {
  if (value == "storage") return HostStateRestorePhase::Storage;
  if (value == "start") return HostStateRestorePhase::Start;
  if (value == "check") return HostStateRestorePhase::Check;
  return std::nullopt;
}

std::string HostdHostStateRestoreSupport::PhaseName(const HostStateRestorePhase phase) {
  switch (phase) {
    case HostStateRestorePhase::Storage:
      return "storage";
    case HostStateRestorePhase::Start:
      return "start";
    case HostStateRestorePhase::Check:
      return "check";
  }
  return "check";
}

bool HostdHostStateRestoreSupport::SourceUsesMountPoint(
    const std::string& source,
    const std::string& mount_point) {
  if (mount_point.empty()) return false;
  std::string root = mount_point;
  while (root.size() > 1 && root.back() == '/') root.pop_back();
  return source == root || source.starts_with(root + "/");
}

std::string HostdHostStateRestoreSupport::RestoreStamp() {
  const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc{};
  gmtime_r(&now, &utc);
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y%m%dT%H%M%SZ", &utc);
  return buffer;
}

nlohmann::json HostdHostStateRestoreSupport::Restore(
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const HostStateRestorePhase phase,
    HostdBackend* backend) const {
  nlohmann::json report{
      {"node", node_name},
      {"phase", PhaseName(phase)},
      {"disks_verified", 0},
      {"disks_remounted", 0},
      {"moved_payloads", nlohmann::json::array()},
      {"restarted_containers", nlohmann::json::array()},
      {"failures", nlohmann::json::array()},
  };
  const auto stamp = RestoreStamp();
  std::vector<std::string> remounted;
  for (const auto& state : local_state_repository_.LoadAllLocalAppliedStates(state_root, node_name)) {
    for (const auto& disk : state.disks) {
      const std::string disk_key = disk.name + "@" + disk.node_name;
      try {
        const auto result = disk_runtime_support_.RestoreDiskAfterHostRestart(
            disk, storage_root, runtime_root, stamp);
        if (result.remounted) {
          remounted.push_back(disk.host_path);
          report["disks_remounted"] = report["disks_remounted"].get<int>() + 1;
          std::cout << "[hostd] mounted disk " << disk_key << " again at "
                    << disk.host_path << "\n";
        } else {
          report["disks_verified"] = report["disks_verified"].get<int>() + 1;
        }
        if (!result.moved_payload_path.empty()) {
          report["moved_payloads"].push_back(result.moved_payload_path);
          std::cout << "[hostd] files written while disk " << disk_key
                    << " was not mounted are in " << result.moved_payload_path << "\n";
        }
        const bool report_disk = phase == HostStateRestorePhase::Start ||
                                 (phase == HostStateRestorePhase::Check && result.remounted);
        if (backend != nullptr && report_disk) {
          backend->UpsertDiskRuntimeState(result.runtime_state);
        }
      } catch (const std::exception& error) {
        report["failures"].push_back(disk_key + ": " + error.what());
      }
    }
  }
  if (const auto error = compose_runtime_support_.RestoreModelNetworkGuards(); error.has_value()) {
    report["failures"].push_back("model network guards: " + *error);
  }
  if (phase != HostStateRestorePhase::Storage && !remounted.empty()) {
    report["restarted_containers"] = RestartContainersUsing(remounted, report["failures"]);
  }
  return report;
}

std::vector<std::string> HostdHostStateRestoreSupport::RestartContainersUsing(
    const std::vector<std::string>& mount_points,
    nlohmann::json& failures) const {
  const auto docker = command_support_.ResolvedDockerCommand();
  int status = 0;
  const auto ids = command_support_.Trim(
      command_support_.RunCommandCapture(docker + " ps -q --no-trunc 2>/dev/null", &status));
  if (status != 0) {
    failures.push_back("cannot list the running containers");
    return {};
  }
  if (ids.empty()) return {};
  std::string id_arguments;
  std::istringstream id_lines(ids);
  for (std::string id; std::getline(id_lines, id);) {
    if (!id.empty()) id_arguments += " " + command_support_.ShellQuote(id);
  }
  const auto mounts = command_support_.RunCommandCapture(
      docker + " inspect --format " +
          command_support_.ShellQuote("{{.Name}}{{range .Mounts}}|{{.Source}}{{end}}") +
          id_arguments + " 2>/dev/null",
      &status);
  if (status != 0) {
    failures.push_back("cannot read the mounts of the running containers");
    return {};
  }
  std::vector<std::string> restarted;
  std::istringstream mount_lines(mounts);
  for (std::string line; std::getline(mount_lines, line);) {
    std::istringstream fields(line);
    std::string name;
    std::getline(fields, name, '|');
    bool uses_disk = false;
    for (std::string source; std::getline(fields, source, '|') && !uses_disk;) {
      for (const auto& mount_point : mount_points) {
        if (SourceUsesMountPoint(source, mount_point)) {
          uses_disk = true;
          break;
        }
      }
    }
    if (!uses_disk) continue;
    if (!name.empty() && name.front() == '/') name.erase(0, 1);
    if (command_support_.RunCommandOk(
            docker + " restart -t 30 " + command_support_.ShellQuote(name) + " >/dev/null 2>&1")) {
      restarted.push_back(name);
      std::cout << "[hostd] restarted container " << name << " on its mounted disk\n";
    } else {
      failures.push_back("cannot restart container " + name);
    }
  }
  return restarted;
}

}  // namespace naim::hostd
