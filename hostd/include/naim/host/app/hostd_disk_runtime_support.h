#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/planning/execution_plan.h"
#include "naim/state/models.h"

namespace naim::hostd {

struct ManagedDiskTrimResult {
  std::size_t candidates = 0;
  std::size_t trimmed = 0;
  std::size_t unsupported = 0;
  std::size_t failed = 0;
  std::uint64_t bytes = 0;
};

// The result of the check of one managed disk after a host restart.
struct ManagedDiskRestoreResult {
  naim::DiskRuntimeState runtime_state;
  bool remounted = false;
  // The folder that got the files written into the empty mount point while the
  // disk was not mounted. Empty when the mount point had no such files.
  std::string moved_payload_path;
};

class HostdDiskRuntimeSupport final {
 public:
  HostdDiskRuntimeSupport(
      const HostdCommandSupport& command_support,
      const HostdDesiredStatePathSupport& path_support,
      const HostdFileSupport& file_support);

  std::optional<naim::DiskSpec> FindDiskInStateByKey(
      const std::optional<naim::DesiredState>& state,
      const std::string& disk_key) const;
  std::pair<std::string, std::string> SplitDiskKey(const std::string& disk_key) const;

  naim::DiskRuntimeState EnsureDesiredDiskRuntimeState(
      const naim::DiskSpec& disk,
      const std::string& disk_key,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const;

  void PersistDiskRuntimeStateForDesiredDisks(
      HostdBackend* backend,
      const naim::DesiredState& desired_node_state,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& status_message) const;

  // Mounts an existing managed disk image again after a host restart. Unlike
  // EnsureDesiredDiskRuntimeState, it never makes a new image: a missing image
  // is an error, because a new empty disk would hide the loss of the data.
  // Files written into the empty mount point are moved aside first.
  ManagedDiskRestoreResult RestoreDiskAfterHostRestart(
      const naim::DiskSpec& disk,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& moved_payload_suffix) const;

  void EnsureDesiredDisksReady(
      HostdBackend* backend,
      const naim::DesiredState& desired_node_state,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const;

  void PersistDiskRuntimeStateForRemovedDisks(
      HostdBackend* backend,
      const std::optional<naim::DesiredState>& previous_state,
      const naim::NodeExecutionPlan& execution_plan) const;

  std::string ManagedDiskImagePath(
      const naim::DiskSpec& disk,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const;

  void RemoveRealDiskMount(
      const naim::DiskRuntimeState& runtime_state,
      const std::optional<std::string>& runtime_root) const;

  static std::optional<unsigned int> ParseLoopDeviceMinor(
      const std::string& device_path);
  static std::uintmax_t RequestedImageSizeBytes(int size_gb);
  static bool ImageRequiresGrowth(std::uintmax_t current_size_bytes, int requested_size_gb);
  static void RequireKnownFilesystemForExistingImage(
      const std::string& image_path,
      const std::string& filesystem_type,
      bool image_created);
  static bool DirectoryHasManagedDiskPayload(const std::filesystem::path& path);
  static std::string MovedPayloadPath(
      const std::string& mount_point,
      const std::string& moved_payload_suffix);

  // Repairs the ext4 journal and grows the filesystem to the device size. An
  // unmounted filesystem gets a full check first: resize2fs refuses an offline
  // resize when the last check is older than the last mount.
  void ReconcileExt4Capacity(
      const std::string& device_path,
      bool mounted,
      const std::string& image_path) const;

  bool IsManagedDiskMountCandidate(
      const std::string& source,
      const std::string& mount_point,
      const std::optional<std::string>& runtime_root) const;
  ManagedDiskTrimResult TrimManagedDisks(
      const std::optional<std::string>& runtime_root) const;

 private:
  bool IsUnderRoot(
      const std::filesystem::path& path,
      const std::optional<std::string>& runtime_root) const;
  std::string SanitizeDiskPathComponent(const std::string& value) const;
  void EnsureDiskDirectory(const std::string& path, const std::string& disk_key) const;
  void RemoveDiskDirectory(
      const std::string& path,
      const std::optional<std::string>& runtime_root) const;
  bool HostCanManageRealDisks() const;
  std::string NormalizeManagedPath(const std::string& path) const;
  std::string NormalizeLoopImagePath(const std::string& image_path) const;
  std::string NormalizeMountPointPath(const std::string& mount_point) const;
  void EnsureLoopDeviceNodeExists(const std::string& device_path) const;
  void EnsureNextLoopDeviceNodeExists() const;
  std::optional<std::string> DetectExistingLoopDevice(const std::string& image_path) const;
  bool LoopDeviceBacksImage(
      const std::string& device_path,
      const std::string& image_path) const;
  std::string RequireLoopDeviceForImage(const std::string& image_path) const;
  std::string DetectFilesystemTypeForDevice(const std::string& device_path) const;
  bool IsPathMounted(const std::string& mount_point) const;
  // An empty mount point is immutable while its disk is not mounted. A service
  // that starts before the disk is mounted then fails to write, and does not
  // make new empty data on the root filesystem. The flag is best effort: a
  // filesystem without the flag keeps the old behavior.
  void SetMountPointImmutable(const std::string& mount_point, bool immutable) const;
  std::optional<std::string> CurrentMountSource(const std::string& mount_point) const;
  bool TryCreateDiskImage(const std::string& image_path) const;
  bool IsSharedManagedDiskImagePath(const std::string& image_path) const;
  naim::DiskRuntimeState BuildDiskRuntimeState(
      const naim::DiskSpec& disk,
      const std::string& runtime_state,
      const std::string& status_message) const;
  naim::DiskRuntimeState EnsureRealDiskMount(
      const naim::DiskSpec& disk,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      bool allow_image_creation = true) const;
  naim::DiskRuntimeState InspectRealDiskRuntime(
      const naim::DiskSpec& disk,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const;

  const HostdCommandSupport& command_support_;
  const HostdDesiredStatePathSupport& path_support_;
  const HostdFileSupport& file_support_;
};

}  // namespace naim::hostd
