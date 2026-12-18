#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_host_state_restore_phase.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/backend/hostd_backend.h"

namespace naim::hostd {

// Brings back the host state that a host restart loses: the loop mounts of the
// managed disks and the host-input guards of the model networks. After a
// restart the desired generation is the same, so the controller sends no new
// assignment, and the applied state on the host is the only source of truth.
class HostdHostStateRestoreSupport final {
 public:
  HostdHostStateRestoreSupport(
      const HostdLocalStateRepository& local_state_repository,
      const HostdDiskRuntimeSupport& disk_runtime_support,
      const HostdComposeRuntimeSupport& compose_runtime_support,
      const HostdCommandSupport& command_support);

  // Returns a report with the counts, the moved payloads, the restarted
  // containers and the failures. A failure of one disk does not stop the
  // restore of the other disks. A failed report to the controller is not a
  // failure of the restore: it is in report_failures and is sent again.
  nlohmann::json Restore(
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      HostStateRestorePhase phase,
      HostdBackend* backend) const;

  static std::optional<HostStateRestorePhase> ParsePhase(const std::string& value);
  static std::string PhaseName(HostStateRestorePhase phase);
  // True when a bind mount source is the mount point or a path under it.
  static bool SourceUsesMountPoint(const std::string& source, const std::string& mount_point);
  // True when both paths exist and are not the same directory. A bind made on
  // an empty mount point is another directory than the disk mounted there now.
  static bool PathsShowDifferentDirectories(
      const std::string& host_path, const std::string& container_path);

 private:
  // Restarts each running container that binds a path of a mounted disk but
  // sees another file system there: it started before the disk was mounted.
  // A hostd in a container without the host PID namespace cannot read the
  // view of a container. Then it restarts the containers of the disks that
  // this run mounted again.
  std::vector<std::string> RestartContainersOnUnmountedView(
      const std::vector<std::string>& mount_points,
      const std::vector<std::string>& remounted_points,
      nlohmann::json& failures) const;
  static std::string RestoreStamp();
  // A file that says that the controller did not get the last disk report.
  static std::filesystem::path ReportPendingMarker(
      const std::string& state_root, const std::string& node_name);

  const HostdLocalStateRepository& local_state_repository_;
  const HostdDiskRuntimeSupport& disk_runtime_support_;
  const HostdComposeRuntimeSupport& compose_runtime_support_;
  const HostdCommandSupport& command_support_;
};

}  // namespace naim::hostd
