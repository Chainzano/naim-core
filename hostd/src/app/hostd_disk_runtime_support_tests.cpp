#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_file_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DiskSpec BuildDisk(
  const std::string& plane_name,
  const std::string& node_name,
  const std::string& disk_name,
  const std::string& host_path) {
  naim::DiskSpec disk;
  disk.name = disk_name;
  disk.plane_name = plane_name;
  disk.node_name = node_name;
  disk.host_path = host_path;
  disk.kind = naim::DiskKind::PlaneShared;
  disk.size_gb = 2;
  return disk;
}

}  // namespace

int hostd_disk_runtime_support_tests() {
  const naim::hostd::HostdCommandSupport command_support;
  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdFileSupport file_support;
  const naim::hostd::HostdDiskRuntimeSupport support(
    command_support,
    path_support,
    file_support);

  {
    const auto [disk_name, node_name] = support.SplitDiskKey("shared@node-a");
    Expect(disk_name == "shared", "SplitDiskKey should return disk name");
    Expect(node_name == "node-a", "SplitDiskKey should return node name");
  }

  {
    const auto loop0 = naim::hostd::HostdDiskRuntimeSupport::ParseLoopDeviceMinor(
      "/dev/loop0");
    const auto loop128 = naim::hostd::HostdDiskRuntimeSupport::ParseLoopDeviceMinor(
      "/dev/loop128");
    Expect(loop0.has_value() && *loop0 == 0, "ParseLoopDeviceMinor should parse loop0");
    Expect(
      loop128.has_value() && *loop128 == 128,
      "ParseLoopDeviceMinor should parse multi-digit loop devices");
    Expect(
      !naim::hostd::HostdDiskRuntimeSupport::ParseLoopDeviceMinor("/dev/loop").has_value(),
      "ParseLoopDeviceMinor should reject missing minor");
    Expect(
      !naim::hostd::HostdDiskRuntimeSupport::ParseLoopDeviceMinor("/dev/loop-control").has_value(),
      "ParseLoopDeviceMinor should reject loop-control");
    Expect(
      !naim::hostd::HostdDiskRuntimeSupport::ParseLoopDeviceMinor("/tmp/loop8").has_value(),
      "ParseLoopDeviceMinor should reject non-/dev loop paths");
  }
  {
    constexpr std::uintmax_t kFortyGiB = 40ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr std::uintmax_t kOneTwentyGiB = 120ULL * 1024ULL * 1024ULL * 1024ULL;
    Expect(
      naim::hostd::HostdDiskRuntimeSupport::RequestedImageSizeBytes(120) ==
        kOneTwentyGiB,
      "requested managed image capacity should use binary GiB");
    Expect(
      naim::hostd::HostdDiskRuntimeSupport::ImageRequiresGrowth(kFortyGiB, 120),
      "a larger desired capacity should grow an existing managed image");
    Expect(
      !naim::hostd::HostdDiskRuntimeSupport::ImageRequiresGrowth(kOneTwentyGiB, 40),
      "a smaller desired capacity must never shrink an existing managed image");
  }

  {
    using naim::hostd::HostdDiskRuntimeSupport;
    bool rejected_unrecognized_image = false;
    try {
      HostdDiskRuntimeSupport::RequireKnownFilesystemForExistingImage(
        "existing.img", "", false);
    } catch (const std::runtime_error& error) {
      rejected_unrecognized_image = std::string(error.what()).find("existing.img") !=
                                    std::string::npos;
    }
    Expect(rejected_unrecognized_image,
           "an existing image with no detected filesystem must be rejected before format");
    HostdDiskRuntimeSupport::RequireKnownFilesystemForExistingImage("existing.img", "ext4", false);
    HostdDiskRuntimeSupport::RequireKnownFilesystemForExistingImage("new.img", "", true);
  }

  {
    namespace fs = std::filesystem;
    const auto temp_root =
      fs::temp_directory_path() /
      ("naim-hostd-disk-namespaces-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto runtime_root = (temp_root / "runtime").string();
    const auto storage_root = (temp_root / "storage").string();
    auto disk = BuildDisk("plane-a", "node-a", "shared", (temp_root / "mount").string());
    const fs::path legacy_path = support.ManagedDiskImagePath(disk, storage_root, runtime_root);
    const auto plane_folder = legacy_path.parent_path().parent_path();
    Expect(legacy_path == plane_folder / "shared" / "shared.img" &&
             plane_folder.filename() == "plane-a" &&
             plane_folder.parent_path().filename() == "disk-images",
           "a disk from before namespaces must keep its image path");
    fs::create_directories(legacy_path.parent_path());
    std::ofstream(legacy_path) << "legacy image";

    disk.storage_namespace = "0123456789abcdef0123456789abcdef";
    const fs::path first_path = support.ManagedDiskImagePath(disk, storage_root, runtime_root);
    Expect(first_path == plane_folder / disk.storage_namespace / "shared" / "shared.img",
           "a new plane must use its own image path even when a legacy image exists");
    fs::create_directories(first_path.parent_path());
    std::ofstream(first_path) << "previous plane image";

    disk.storage_namespace = "fedcba9876543210fedcba9876543210";
    const fs::path second_path = support.ManagedDiskImagePath(disk, storage_root, runtime_root);
    Expect(second_path == plane_folder / disk.storage_namespace / "shared" / "shared.img" &&
             !fs::exists(second_path) && fs::exists(first_path) && fs::exists(legacy_path),
           "recreating a plane must not select or change a prior image");
    {
      std::ifstream legacy_image(legacy_path);
      std::ifstream previous_image(first_path);
      std::string contents;
      std::getline(legacy_image, contents);
      Expect(contents == "legacy image", "the legacy image contents must stay intact");
      std::getline(previous_image, contents);
      Expect(contents == "previous plane image", "the previous image contents must stay intact");
    }
    disk.node_name = "node-b";
    disk.size_gb = 10;
    Expect(support.ManagedDiskImagePath(disk, storage_root, runtime_root) == second_path,
           "shared image paths must stay the same across nodes and size changes");

    disk.kind = naim::DiskKind::WorkerPrivate;
    const fs::path private_b = support.ManagedDiskImagePath(disk, storage_root, runtime_root);
    disk.node_name = "node-a";
    const fs::path private_a = support.ManagedDiskImagePath(disk, storage_root, runtime_root);
    Expect(private_a != private_b &&
             private_a.parent_path().filename() == "node-a" &&
             private_b.parent_path().filename() == "node-b" &&
             private_a.parent_path().parent_path().filename() == disk.storage_namespace &&
             private_b.parent_path().parent_path().filename() == disk.storage_namespace,
           "private disks must preserve their node placement and plane namespace");

    for (const auto* invalid : {
           "../other", "0123456789ABCDEF0123456789ABCDEF", "0123456789abcdef"}) {
      disk.storage_namespace = invalid;
      bool rejected = false;
      try {
        (void)support.ManagedDiskImagePath(disk, storage_root, runtime_root);
      } catch (const std::invalid_argument&) {
        rejected = true;
      }
      Expect(rejected, "an invalid namespace must not select any image path");
    }
    bool rejected_apply = false;
    try {
      (void)support.EnsureDesiredDiskRuntimeState(
        disk, "shared@node-a", storage_root, runtime_root);
    } catch (const std::invalid_argument&) {
      rejected_apply = true;
    }
    Expect(rejected_apply && !fs::exists(disk.host_path),
           "disk application must reject an invalid namespace before changing the mount path");
    std::error_code cleanup_error;
    fs::remove_all(temp_root, cleanup_error);
  }

  {
    namespace fs = std::filesystem;
    const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-hostd-disk-payload-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code cleanup_error;
    fs::remove_all(temp_root, cleanup_error);
    fs::create_directories(temp_root);
    Expect(
      !naim::hostd::HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(temp_root),
      "an empty mount point should be safe for a managed disk");
    std::ofstream(temp_root / ".naim-disk-info") << "managed_by=naim-hostd\n";
    Expect(
      !naim::hostd::HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(temp_root),
      "the managed disk marker should not be treated as hidden payload");
    fs::remove(temp_root / ".naim-disk-info", cleanup_error);
    fs::create_directories(temp_root / ".naim-disk-info");
    Expect(
      naim::hostd::HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(temp_root),
      "a directory named like the managed disk marker should block a mount");
    fs::remove_all(temp_root / ".naim-disk-info", cleanup_error);
    std::ofstream(temp_root / ".naim-disk-info") << "managed_by=naim-hostd\n";
    std::ofstream(temp_root / "model.bin") << "payload";
    Expect(
      naim::hostd::HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(temp_root),
      "a regular file should block a managed disk mount");
    fs::remove(temp_root / "model.bin", cleanup_error);
    fs::create_directories(temp_root / "state");
    Expect(
      naim::hostd::HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(temp_root),
      "a subdirectory should block a managed disk mount");
    fs::remove_all(temp_root, cleanup_error);
  }

  {
    naim::DesiredState state;
    state.plane_name = "plane-a";
    state.disks.push_back(BuildDisk("plane-a", "node-a", "shared", "/tmp/shared"));
    const auto disk = support.FindDiskInStateByKey(state, "shared@node-a");
    Expect(disk.has_value(), "FindDiskInStateByKey should find disk");
    Expect(disk->name == "shared", "FindDiskInStateByKey should preserve name");
  }

  {
    namespace fs = std::filesystem;
    const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-hostd-disk-runtime-support-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code cleanup_error;
    fs::remove_all(temp_root, cleanup_error);
    fs::create_directories(temp_root);
    const auto disk = BuildDisk(
      "plane-b",
      "node-b",
      "shared",
      (temp_root / "runtime-disk").string());
    const auto state = support.EnsureDesiredDiskRuntimeState(
      disk,
      "shared@node-b",
      "/storage",
      temp_root.string());
    Expect(
      state.runtime_state == "directory-backed-fallback" ||
        state.runtime_state == "mounted",
      "EnsureDesiredDiskRuntimeState should realize disk runtime");
    Expect(fs::exists(temp_root / "runtime-disk"), "realized disk path should exist");
    fs::remove_all(temp_root, cleanup_error);
  }

  {
    namespace fs = std::filesystem;
    const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-hostd-retained-image-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path mount_path = temp_root / "mount";
    const fs::path image_path = temp_root / "disk.img";
    fs::create_directories(mount_path);
    std::ofstream(image_path) << "retained data";
    naim::DiskRuntimeState runtime_state;
    runtime_state.mount_point = mount_path.string();
    runtime_state.image_path = image_path.string();
    support.RemoveRealDiskMount(runtime_state, temp_root.string());
    Expect(!fs::exists(mount_path), "removed disk mount path should be cleaned up");
    std::ifstream image(image_path);
    std::string contents;
    std::getline(image, contents);
    Expect(contents == "retained data", "removing a placement must retain its disk image");
    fs::create_directories(mount_path);
    std::ofstream(mount_path / "unexpected-data") << "keep this";
    bool rejected_payload = false;
    try {
      support.RemoveRealDiskMount(runtime_state, temp_root.string());
    } catch (const std::runtime_error&) {
      rejected_payload = true;
    }
    Expect(rejected_payload, "unexpected data in a disk mount path must block removal");
    Expect(fs::exists(mount_path / "unexpected-data"),
           "failed removal must retain unexpected mount path data");
    Expect(fs::exists(image_path), "failed removal must retain the disk image");
    std::error_code cleanup_error;
    fs::remove_all(temp_root, cleanup_error);
  }

  {
    namespace fs = std::filesystem;
    const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-hostd-disk-trim-candidate-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path managed_mount = temp_root / "managed";
    const fs::path unmarked_mount = temp_root / "unmarked";
    fs::create_directories(managed_mount);
    fs::create_directories(unmarked_mount);
    std::ofstream marker(managed_mount / ".naim-disk-info");
    marker << "managed_by=naim-hostd\n";
    marker.close();

    Expect(
      support.IsManagedDiskMountCandidate(
        "/dev/loop19",
        managed_mount.string(),
        temp_root.string()),
      "a marked loop mount under runtime root should be trim eligible");
    Expect(
      !support.IsManagedDiskMountCandidate(
        "/dev/nvme0n1p1",
        managed_mount.string(),
        temp_root.string()),
      "a non-loop mount must not be trim eligible");
    Expect(
      !support.IsManagedDiskMountCandidate(
        "/dev/loop20",
        unmarked_mount.string(),
        temp_root.string()),
      "an unmarked mount must not be trim eligible");
    Expect(
      !support.IsManagedDiskMountCandidate(
        "/dev/loop21",
        managed_mount.string(),
        (temp_root / "other-root").string()),
      "a mount outside runtime root must not be trim eligible");

    std::error_code cleanup_error;
    fs::remove_all(temp_root, cleanup_error);
  }

  {
    // An image that was mounted after its last check: resize2fs refuses an
    // offline resize of it unless e2fsck -f runs first. A regular file stands
    // in for the loop device.
    namespace fs = std::filesystem;
    const bool tools_present = fs::exists("/usr/sbin/mkfs.ext4") &&
                               fs::exists("/usr/sbin/debugfs") &&
                               fs::exists("/usr/sbin/dumpe2fs") &&
                               fs::exists("/usr/sbin/e2fsck") &&
                               fs::exists("/usr/sbin/resize2fs");
    if (tools_present) {
      const fs::path temp_root =
        fs::temp_directory_path() /
        ("naim-hostd-ext4-reconcile-tests-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
      fs::create_directories(temp_root);
      const std::string image = (temp_root / "disk.img").string();
      const std::string quoted = command_support.ShellQuote(image);
      std::ofstream(image).close();
      fs::resize_file(image, 32ULL * 1024ULL * 1024ULL);
      Expect(
        command_support.RunCommandOk(
          "/usr/sbin/mkfs.ext4 -F -q -b 4096 " + quoted + " >/dev/null 2>&1"),
        "mkfs.ext4 should format the test image");
      Expect(
        command_support.RunCommandOk(
          "/usr/sbin/debugfs -w -R 'ssv mtime 20301231000000' " + quoted +
          " >/dev/null 2>&1"),
        "debugfs should set a last mount time after the last check");
      fs::resize_file(image, 64ULL * 1024ULL * 1024ULL);
      Expect(
        !command_support.RunCommandOk("/usr/sbin/resize2fs " + quoted + " >/dev/null 2>&1"),
        "resize2fs alone should refuse an image mounted after its last check");
      support.ReconcileExt4Capacity(image, false, image);
      const std::string block_count = command_support.Trim(command_support.RunCommandCapture(
        "/usr/sbin/dumpe2fs -h " + quoted +
        " 2>/dev/null | sed -n 's/^Block count: *//p'"));
      Expect(block_count == "16384", "the filesystem should grow to the image size");
      std::error_code cleanup_error;
      fs::remove_all(temp_root, cleanup_error);
      std::cout << "ok: hostd-disk-runtime-support-ext4-reconcile-after-mount\n";
    } else {
      std::cout << "skip: hostd-disk-runtime-support-ext4-reconcile-after-mount (no e2fsprogs)\n";
    }
  }

  std::cout << "ok: hostd-disk-runtime-support-split-key\n";
  std::cout << "ok: hostd-disk-runtime-support-loop-minor-parse\n";
  std::cout << "ok: hostd-disk-runtime-support-grow-only-capacity\n";
  std::cout << "ok: hostd-disk-runtime-support-format-new-images-only\n";
  std::cout << "ok: hostd-disk-runtime-support-storage-namespaces\n";
  std::cout << "ok: hostd-disk-runtime-support-hidden-payload-guard\n";
  std::cout << "ok: hostd-disk-runtime-support-find-disk\n";
  std::cout << "ok: hostd-disk-runtime-support-realize-disk\n";
  std::cout << "ok: hostd-disk-runtime-support-trim-candidate-safety\n";
  return 0;

}
