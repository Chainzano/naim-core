#include "naim/host/app/hostd_host_state_restore_support.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include <sys/stat.h>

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

bool HostdHostStateRestoreSupport::PathsShowDifferentDirectories(
    const std::string& host_path,
    const std::string& container_path) {
  struct stat host_view {};
  struct stat container_view {};
  return ::stat(host_path.c_str(), &host_view) == 0 &&
         ::stat(container_path.c_str(), &container_view) == 0 &&
         (host_view.st_dev != container_view.st_dev || host_view.st_ino != container_view.st_ino);
}

std::filesystem::path HostdHostStateRestoreSupport::ReportPendingMarker(
    const std::string& state_root,
    const std::string& node_name) {
  return std::filesystem::path(state_root) / node_name / "host-state-report-pending";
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
      {"report_failures", nlohmann::json::array()},
  };
  const auto stamp = RestoreStamp();
  // At boot hostd can start before the controller. A report that failed is
  // sent again, for all disks, by the next run that has the controller.
  const auto pending_marker = ReportPendingMarker(state_root, node_name);
  const bool report_all =
      phase == HostStateRestorePhase::Start || std::filesystem::exists(pending_marker);
  bool report_failed = false;
  bool reported = false;
  std::vector<std::string> mounted;
  std::vector<std::string> remounted;
  for (const auto& state : local_state_repository_.LoadAllLocalAppliedStates(state_root, node_name)) {
    for (const auto& disk : state.disks) {
      const std::string disk_key = disk.name + "@" + disk.node_name;
      try {
        const auto result = disk_runtime_support_.RestoreDiskAfterHostRestart(
            disk, storage_root, runtime_root, stamp);
        if (result.runtime_state.runtime_state == "mounted") {
          mounted.push_back(disk.host_path);
        }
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
        const bool report_disk = report_all || result.remounted;
        if (backend != nullptr && report_disk && !report_failed) {
          try {
            backend->UpsertDiskRuntimeState(result.runtime_state);
            reported = true;
          } catch (const std::exception& error) {
            // The disk is restored; only its report waits for the controller.
            report_failed = true;
            report["report_failures"].push_back(disk_key + ": " + error.what());
          }
        }
      } catch (const std::exception& error) {
        report["failures"].push_back(disk_key + ": " + error.what());
      }
    }
  }
  if (backend != nullptr) {
    std::error_code marker_error;
    if (report_failed) {
      std::filesystem::create_directories(pending_marker.parent_path(), marker_error);
      std::ofstream(pending_marker) << RestoreStamp() << "\n";
    } else if (report_all && (reported || report["failures"].empty())) {
      std::filesystem::remove(pending_marker, marker_error);
    }
  }
  // Docker runs after the storage phase only: that phase must not start it.
  const bool docker_runs = phase != HostStateRestorePhase::Storage;
  if (const auto error = compose_runtime_support_.RestoreModelNetworkGuards(docker_runs);
      error.has_value()) {
    report["failures"].push_back("model network guards: " + *error);
  }
  if (docker_runs && !mounted.empty()) {
    report["restarted_containers"] =
        RestartContainersOnUnmountedView(mounted, remounted, report["failures"]);
  }
  return report;
}

std::vector<std::string> HostdHostStateRestoreSupport::RestartContainersOnUnmountedView(
    const std::vector<std::string>& mount_points,
    const std::vector<std::string>& remounted_points,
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
          command_support_.ShellQuote(
              "{{.Name}}|{{.State.Pid}}{{range .Mounts}}|{{.Source}}>{{.Destination}}{{end}}") +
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
    std::string pid;
    std::getline(fields, name, '|');
    std::getline(fields, pid, '|');
    if (pid.empty() || pid == "0") continue;
    const std::string container_root = "/proc/" + pid + "/root";
    const bool view_readable = std::filesystem::exists(container_root);
    bool stale_view = false;
    for (std::string mount; std::getline(fields, mount, '|') && !stale_view;) {
      const auto separator = mount.find('>');
      if (separator == std::string::npos) continue;
      const auto source = mount.substr(0, separator);
      const auto destination = mount.substr(separator + 1);
      for (const auto& mount_point : mount_points) {
        if (!SourceUsesMountPoint(source, mount_point)) continue;
        stale_view = view_readable
                         ? PathsShowDifferentDirectories(source, container_root + destination)
                         : std::find(remounted_points.begin(), remounted_points.end(),
                                     mount_point) != remounted_points.end();
        break;
      }
    }
    if (!stale_view) continue;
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
