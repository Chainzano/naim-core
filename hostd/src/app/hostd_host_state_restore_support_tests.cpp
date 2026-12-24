#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <unistd.h>

#include "naim/core/platform_compat.h"
#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_host_state_restore_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/backend/hostd_backend.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// A controller that is not reachable until it is set online.
class StartingControllerBackend final : public naim::hostd::HostdBackend {
 public:
  bool online = false;
  int reported_disks = 0;

  std::optional<naim::HostAssignment> ClaimNextHostAssignment(
      const std::string&, bool, bool, bool) override {
    return std::nullopt;
  }
  bool TransitionClaimedHostAssignment(
      int, naim::HostAssignmentStatus, const std::string&) override {
    return false;
  }
  bool UpdateHostAssignmentProgress(int, const nlohmann::json&) override { return false; }
  nlohmann::json RequestModelArtifactChunk(
      const std::string&, const std::string&, const std::string&, std::uintmax_t,
      std::uintmax_t, int) override {
    return {};
  }
  nlohmann::json LoadModelArtifactChunk(const std::string&, int) override { return {}; }
  nlohmann::json RequestModelArtifactManifest(
      const std::string&, const std::string&, const std::vector<std::string>&, int) override {
    return {};
  }
  nlohmann::json LoadModelArtifactManifest(const std::string&, int) override { return {}; }
  nlohmann::json RequestFileTransferTicket(
      const std::string&, const std::string&, const std::vector<std::string>&, int) override {
    return {};
  }
  nlohmann::json ValidateFileTransferTicket(const std::string&, const std::string&) override {
    return {};
  }
  nlohmann::json RequestFileUploadTicket(
      const std::string&, const std::string&, const std::string&, const std::string&,
      std::uintmax_t, bool, int) override {
    return {};
  }
  nlohmann::json ValidateFileUploadTicket(const std::string&, const std::string&) override {
    return {};
  }
  void UpsertHostObservation(const naim::HostObservation&) override {}
  void UpsertHostTelemetry(const naim::HostTelemetryFrame&) override {}
  void AppendEvent(const naim::EventRecord&) override {}
  void UpsertDiskRuntimeState(const naim::DiskRuntimeState&) override {
    if (!online) {
      throw std::runtime_error("failed to connect to controller target");
    }
    ++reported_disks;
  }
  std::optional<naim::DiskRuntimeState> LoadDiskRuntimeState(
      const std::string&, const std::string&) override {
    return std::nullopt;
  }
};

}  // namespace

int hostd_host_state_restore_support_tests() {
  namespace fs = std::filesystem;
  using naim::hostd::HostdDiskRuntimeSupport;
  using naim::hostd::HostdHostStateRestoreSupport;
  using naim::hostd::HostStateRestorePhase;

  Expect(
      HostdDiskRuntimeSupport::MovedPayloadPath("/disks/app/private/", "20261213T125600Z") ==
          "/disks/app/private.unmounted-20261213T125600Z",
      "the moved payload is a sibling of the mount point");
  std::cout << "ok: hostd-host-state-restore-moved-payload-path\n";

  Expect(
      HostdHostStateRestoreSupport::SourceUsesMountPoint("/disks/app/private", "/disks/app/private/"),
      "the mount point itself is a use of the disk");
  Expect(
      HostdHostStateRestoreSupport::SourceUsesMountPoint("/disks/app/private/data", "/disks/app/private"),
      "a path under the mount point is a use of the disk");
  Expect(
      !HostdHostStateRestoreSupport::SourceUsesMountPoint("/disks/app/private-b", "/disks/app/private"),
      "a sibling with the same prefix is not a use of the disk");
  Expect(
      !HostdHostStateRestoreSupport::SourceUsesMountPoint("/disks/app/private", ""),
      "an empty mount point matches nothing");
  std::cout << "ok: hostd-host-state-restore-container-mount-match\n";

  {
    const fs::path views =
        fs::temp_directory_path() / ("naim-host-state-views-" + std::to_string(::getpid()));
    fs::create_directories(views / "disk");
    fs::create_directories(views / "empty-mount-point");
    Expect(
        !HostdHostStateRestoreSupport::PathsShowDifferentDirectories(
            (views / "disk").string(), (views / "disk" / ".").string()),
        "a bind of the mounted disk shows the same directory");
    Expect(
        HostdHostStateRestoreSupport::PathsShowDifferentDirectories(
            (views / "disk").string(), (views / "empty-mount-point").string()),
        "a bind made on the empty mount point shows another directory");
    Expect(
        !HostdHostStateRestoreSupport::PathsShowDifferentDirectories(
            (views / "disk").string(), (views / "missing").string()),
        "a path that cannot be read is not a reason to restart");
    std::error_code views_error;
    fs::remove_all(views, views_error);
    std::cout << "ok: hostd-host-state-restore-container-view\n";
  }

  for (const auto phase : {HostStateRestorePhase::Storage, HostStateRestorePhase::Start,
                           HostStateRestorePhase::Check}) {
    const auto parsed =
        HostdHostStateRestoreSupport::ParsePhase(HostdHostStateRestoreSupport::PhaseName(phase));
    Expect(parsed.has_value() && *parsed == phase, "each phase name parses back");
  }
  Expect(!HostdHostStateRestoreSupport::ParsePhase("boot").has_value(), "an unknown phase is refused");
  std::cout << "ok: hostd-host-state-restore-phase-names\n";

  if (naim::platform::HasElevatedPrivileges()) {
    // As root the restore uses real loop devices; the disk tests cover them.
    std::cout << "skip: hostd-host-state-restore-applied-disks (root)\n";
    return 0;
  }
  const fs::path temp_root =
      fs::temp_directory_path() / ("naim-host-state-restore-" + std::to_string(::getpid()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  const std::string state_root = (temp_root / "state").string();
  naim::DesiredState state;
  state.plane_name = "plane-a";
  naim::NodeInventory node;
  node.name = "node-a";
  state.nodes.push_back(node);
  naim::DiskSpec disk;
  disk.name = "app-plane-a-private";
  disk.plane_name = "plane-a";
  disk.node_name = "node-a";
  disk.host_path = (temp_root / "disks" / "app-plane-a" / "private").string();
  disk.kind = naim::DiskKind::AppPrivate;
  disk.size_gb = 1;
  state.disks.push_back(disk);

  const naim::hostd::HostdLocalStatePathSupport local_paths;
  const naim::hostd::HostdLocalStateRepository local_states(local_paths);
  local_states.SaveLocalAppliedState(state_root, "node-a", state, std::string("plane-a"));
  const naim::hostd::HostdCommandSupport commands;
  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdFileSupport files;
  const HostdDiskRuntimeSupport disks(commands, path_support, files);
  const naim::hostd::HostdPeerImageSupport peer_images(commands);
  const naim::hostd::HostdComposeRuntimeSupport compose(commands, peer_images);
  const auto report = HostdHostStateRestoreSupport(local_states, disks, compose, commands)
                          .Restore("node-a", "/storage", temp_root.string(), state_root,
                                   HostStateRestorePhase::Storage, nullptr);
  Expect(report.at("phase") == "storage", "the report names its phase");
  Expect(report.at("disks_verified") == 1, "the applied disk is checked");
  Expect(report.at("disks_remounted") == 0, "a directory-backed disk is not mounted again");
  Expect(report.at("restarted_containers").empty(), "the storage phase restarts no container");
  Expect(fs::is_directory(disk.host_path), "the disk path of the applied state exists");
  std::cout << "ok: hostd-host-state-restore-applied-disks\n";

  const HostdHostStateRestoreSupport restore(local_states, disks, compose, commands);
  const fs::path marker = fs::path(state_root) / "node-a" / "host-state-report-pending";
  StartingControllerBackend controller;
  const auto offline = restore.Restore(
      "node-a", "/storage", temp_root.string(), state_root, HostStateRestorePhase::Start,
      &controller);
  Expect(offline.at("failures").empty(), "a controller that is not ready is not a restore failure");
  Expect(offline.at("report_failures").size() == 1, "one failed report stops the other reports");
  Expect(fs::exists(marker), "a failed report is kept for the next run");
  controller.online = true;
  restore.Restore(
      "node-a", "/storage", temp_root.string(), state_root, HostStateRestorePhase::Check,
      &controller);
  Expect(controller.reported_disks == 1, "the next check reports all disks again");
  Expect(!fs::exists(marker), "a report that passed clears the pending report");
  restore.Restore(
      "node-a", "/storage", temp_root.string(), state_root, HostStateRestorePhase::Check,
      &controller);
  Expect(controller.reported_disks == 1, "a check without changes sends no report");
  fs::remove_all(temp_root, cleanup_error);
  std::cout << "ok: hostd-host-state-restore-report-retry\n";
  return 0;
}
