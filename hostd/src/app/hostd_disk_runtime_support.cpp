#include "naim/host/app/hostd_disk_runtime_support.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "naim/core/platform_compat.h"

#if defined(__linux__)
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::hostd {

namespace {

void ValidateDiskImageNamespace(const std::string& storage_namespace) {
  if (!storage_namespace.empty() &&
      (storage_namespace.size() != 32 ||
       storage_namespace.find_first_not_of("0123456789abcdef") != std::string::npos)) {
    throw std::invalid_argument("invalid managed disk storage namespace");
  }
}

#if defined(__linux__)
std::string DecodeProcMountField(const std::string& value) {
  std::string decoded;
  decoded.reserve(value.size());
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (value[index] == '\\' && index + 3 < value.size() &&
        value[index + 1] >= '0' && value[index + 1] <= '7' &&
        value[index + 2] >= '0' && value[index + 2] <= '7' &&
        value[index + 3] >= '0' && value[index + 3] <= '7') {
      const int decoded_value =
          (value[index + 1] - '0') * 64 +
          (value[index + 2] - '0') * 8 +
          (value[index + 3] - '0');
      decoded.push_back(static_cast<char>(decoded_value));
      index += 3;
      continue;
    }
    decoded.push_back(value[index]);
  }
  return decoded;
}
#endif

}  // namespace

HostdDiskRuntimeSupport::HostdDiskRuntimeSupport(
    const HostdCommandSupport& command_support,
    const HostdDesiredStatePathSupport& path_support,
    const HostdFileSupport& file_support)
    : command_support_(command_support),
      path_support_(path_support),
      file_support_(file_support) {}

bool HostdDiskRuntimeSupport::IsUnderRoot(
    const std::filesystem::path& path,
    const std::optional<std::string>& runtime_root) const {
  if (!runtime_root.has_value()) {
    return false;
  }

  const std::filesystem::path normalized_path = path.lexically_normal();
  const std::filesystem::path normalized_root =
      std::filesystem::path(*runtime_root).lexically_normal();
  const auto path_text = normalized_path.generic_string();
  const auto root_text = normalized_root.generic_string();

  if (root_text == "/") {
    return !path_text.empty() && path_text.front() == '/';
  }

  return path_text == root_text ||
         (path_text.size() > root_text.size() &&
          path_text.compare(0, root_text.size(), root_text) == 0 &&
          path_text[root_text.size()] == '/');
}

std::string HostdDiskRuntimeSupport::SanitizeDiskPathComponent(
    const std::string& value) const {
  std::string result;
  result.reserve(value.size());
  for (char ch : value) {
    if (std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '-' || ch == '_') {
      result.push_back(ch);
    } else {
      result.push_back('_');
    }
  }
  return result;
}

std::string HostdDiskRuntimeSupport::ManagedDiskImagePath(
    const naim::DiskSpec& disk,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  ValidateDiskImageNamespace(disk.storage_namespace);
  const bool shared = disk.kind == naim::DiskKind::PlaneShared;
  const std::filesystem::path base(path_support_.RebaseManagedPath(
      std::string(HostdDesiredStatePathSupport::kDefaultManagedStorageRoot) + "/disk-images",
      storage_root,
      runtime_root,
      naim::IsNodeLocalDiskKind(disk.kind) ? std::optional<std::string>(disk.node_name)
                                          : std::nullopt));
  auto plane_folder = base / SanitizeDiskPathComponent(disk.plane_name);
  if (!disk.storage_namespace.empty()) {
    plane_folder /= disk.storage_namespace;
  }
  return (plane_folder /
          (shared ? "shared" : SanitizeDiskPathComponent(disk.node_name)) /
          (SanitizeDiskPathComponent(disk.name) + ".img"))
      .string();
}

void HostdDiskRuntimeSupport::EnsureDiskDirectory(
    const std::string& path,
    const std::string& disk_key) const {
  std::filesystem::create_directories(path);
  file_support_.WriteTextFile(
      (std::filesystem::path(path) / ".naim-disk-info").string(),
      "disk=" + disk_key + "\nmanaged_by=naim-hostd\n");
}

void HostdDiskRuntimeSupport::RemoveDiskDirectory(
    const std::string& path,
    const std::optional<std::string>& runtime_root) const {
  const std::filesystem::path disk_path(path);
  if (!IsUnderRoot(disk_path, runtime_root)) {
    return;
  }
  if (DirectoryHasManagedDiskPayload(disk_path)) {
    throw std::runtime_error(
        "managed disk mount path contains data after unmount: '" + path + "'");
  }

  std::error_code error;
  std::filesystem::remove_all(disk_path, error);
  if ((error == std::errc::permission_denied ||
       error == std::errc::operation_not_permitted) &&
      std::filesystem::exists(disk_path) &&
      disk_path.has_parent_path()) {
    const std::filesystem::path parent = disk_path.parent_path();
    const std::string helper_image = "naim/base-runtime:dev";
    const std::string docker = command_support_.ResolvedDockerCommand();
    if (!command_support_.RunCommandOk(
            docker + " image inspect " + command_support_.ShellQuote(helper_image) +
            " >/dev/null 2>&1")) {
      command_support_.RunCommandOk(
          docker + " pull " + command_support_.ShellQuote(helper_image) +
          " >/dev/null 2>&1");
    }
    const std::string helper_command =
        docker + " run --rm --user 0:0" +
        " -v " + command_support_.ShellQuote(parent.string() + ":/cleanup-parent") +
        " --entrypoint /bin/rm " + command_support_.ShellQuote(helper_image) +
        " -rf -- " +
        command_support_.ShellQuote("/cleanup-parent/" + disk_path.filename().string());
    if (command_support_.RunCommandOk(helper_command)) {
      error.clear();
      std::filesystem::remove_all(disk_path, error);
    }
  }
  if (error) {
    throw std::runtime_error(
        "failed to remove managed disk path '" + path + "': " + error.message());
  }
}

bool HostdDiskRuntimeSupport::HostCanManageRealDisks() const {
  return naim::platform::HasElevatedPrivileges();
}

std::string HostdDiskRuntimeSupport::NormalizeManagedPath(const std::string& path) const {
  std::error_code error;
  const auto normalized = std::filesystem::weakly_canonical(path, error);
  if (!error) {
    return normalized.string();
  }
  return std::filesystem::path(path).lexically_normal().string();
}

std::string HostdDiskRuntimeSupport::NormalizeLoopImagePath(
    const std::string& image_path) const {
  return NormalizeManagedPath(image_path);
}

std::string HostdDiskRuntimeSupport::NormalizeMountPointPath(
    const std::string& mount_point) const {
  return NormalizeManagedPath(mount_point);
}

std::optional<unsigned int> HostdDiskRuntimeSupport::ParseLoopDeviceMinor(
    const std::string& device_path) {
  constexpr std::string_view prefix = "/dev/loop";
  if (device_path.rfind(prefix, 0) != 0 || device_path.size() == prefix.size()) {
    return std::nullopt;
  }
  unsigned long long value = 0;
  for (std::size_t index = prefix.size(); index < device_path.size(); ++index) {
    const char ch = device_path[index];
    if (!std::isdigit(static_cast<unsigned char>(ch))) {
      return std::nullopt;
    }
    value = value * 10 + static_cast<unsigned long long>(ch - '0');
    if (value > std::numeric_limits<unsigned int>::max()) {
      return std::nullopt;
    }
  }
  return static_cast<unsigned int>(value);
}

void HostdDiskRuntimeSupport::EnsureLoopDeviceNodeExists(
    const std::string& device_path) const {
  if (std::filesystem::exists(device_path)) {
    return;
  }
  const auto minor = ParseLoopDeviceMinor(device_path);
  if (!minor.has_value()) {
    return;
  }
  if (!HostCanManageRealDisks()) {
    return;
  }
  const std::string quoted_path = command_support_.ShellQuote(device_path);
  const std::string minor_text = std::to_string(*minor);
  const bool created = command_support_.RunCommandOk(
      "if [ ! -e " + quoted_path + " ]; then mknod -m 660 " + quoted_path +
      " b 7 " + minor_text + "; fi");
  if (!created || !std::filesystem::exists(device_path)) {
    throw std::runtime_error(
        "failed to create loop device node '" + device_path + "'");
  }
  command_support_.RunCommandOk(
      "chown root:disk " + quoted_path + " >/dev/null 2>&1 || true");
}

void HostdDiskRuntimeSupport::EnsureNextLoopDeviceNodeExists() const {
#if defined(__linux__)
  if (HostCanManageRealDisks()) {
    const int control = ::open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    if (control < 0)
      throw std::runtime_error("cannot open loop-control for managed disk allocation");
    const int minor = ::ioctl(control, LOOP_CTL_GET_FREE);
    ::close(control);
    if (minor < 0)
      throw std::runtime_error("cannot allocate a free loop device");
    EnsureLoopDeviceNodeExists("/dev/loop" + std::to_string(minor));
    return;
  }
#endif
  const std::string next_device = command_support_.Trim(
      command_support_.RunCommandCapture("/usr/sbin/losetup -f 2>/dev/null || true"));
  if (!next_device.empty()) {
    EnsureLoopDeviceNodeExists(next_device);
  }
}

std::optional<std::string> HostdDiskRuntimeSupport::DetectExistingLoopDevice(
    const std::string& image_path) const {
  const std::array<std::string, 2> candidates = {
      image_path,
      NormalizeLoopImagePath(image_path),
  };
  for (const auto& candidate : candidates) {
    if (candidate.empty()) {
      continue;
    }
    const std::string output =
        command_support_.RunCommandCapture(
            "/usr/sbin/losetup -j " + command_support_.ShellQuote(candidate) +
            " 2>/dev/null || true");
    const std::string trimmed = command_support_.Trim(output);
    if (trimmed.empty()) {
      continue;
    }
    const auto colon = trimmed.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    return trimmed.substr(0, colon);
  }
  return std::nullopt;
}

bool HostdDiskRuntimeSupport::LoopDeviceBacksImage(
    const std::string& device_path,
    const std::string& image_path) const {
#if defined(__linux__)
  if (!ParseLoopDeviceMinor(device_path).has_value()) {
    return false;
  }
  EnsureLoopDeviceNodeExists(device_path);
  struct stat image_status {};
  if (::stat(image_path.c_str(), &image_status) != 0) {
    return false;
  }
  const int descriptor = ::open(device_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return false;
  }
  struct loop_info64 loop_status {};
  const bool matches =
      ::ioctl(descriptor, LOOP_GET_STATUS64, &loop_status) == 0 &&
      loop_status.lo_inode == static_cast<decltype(loop_status.lo_inode)>(image_status.st_ino) &&
      loop_status.lo_device == static_cast<decltype(loop_status.lo_device)>(image_status.st_dev);
  ::close(descriptor);
  return matches;
#else
  (void)device_path;
  (void)image_path;
  return false;
#endif
}

std::string HostdDiskRuntimeSupport::RequireLoopDeviceForImage(
    const std::string& image_path) const {
  if (const auto existing = DetectExistingLoopDevice(image_path); existing.has_value()) {
    // A privileged hostd container has a private /dev tmpfs. The host kernel
    // can retain the loop attachment while the corresponding device node is
    // absent inside the container (for example after dynamic loop allocation).
    EnsureLoopDeviceNodeExists(*existing);
    return *existing;
  }
  const std::string attach_path = NormalizeLoopImagePath(image_path);

  std::string last_output;
  for (int attempt = 0; attempt < 2; ++attempt) {
    EnsureNextLoopDeviceNodeExists();
    const std::string output =
        command_support_.RunCommandCapture(
            "/usr/sbin/losetup --find --show " + command_support_.ShellQuote(attach_path) +
            " 2>&1");
    const std::string loop_device = command_support_.Trim(output);
    if (ParseLoopDeviceMinor(loop_device).has_value()) {
      EnsureLoopDeviceNodeExists(loop_device);
      return loop_device;
    }
    last_output = loop_device;
    if (attempt == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }

  std::string message = "failed to attach loop device for image '" + image_path + "'";
  if (!last_output.empty()) {
    message += ": " + last_output;
  }
  throw std::runtime_error(message);
}

std::string HostdDiskRuntimeSupport::DetectFilesystemTypeForDevice(
    const std::string& device_path) const {
  return command_support_.Trim(
      command_support_.RunCommandCapture(
          "/usr/sbin/blkid -o value -s TYPE " + command_support_.ShellQuote(device_path) +
          " 2>/dev/null || true"));
}

bool HostdDiskRuntimeSupport::IsPathMounted(const std::string& mount_point) const {
  if (command_support_.RunCommandOk(
          "/usr/bin/mountpoint -q " + command_support_.ShellQuote(mount_point) +
          " >/dev/null 2>&1")) {
    return true;
  }
  const std::string normalized_mount_point = NormalizeMountPointPath(mount_point);
  return normalized_mount_point != mount_point &&
         command_support_.RunCommandOk(
             "/usr/bin/mountpoint -q " +
             command_support_.ShellQuote(normalized_mount_point) + " >/dev/null 2>&1");
}

std::optional<std::string> HostdDiskRuntimeSupport::CurrentMountSource(
    const std::string& mount_point) const {
  const std::array<std::string, 2> candidates = {
      mount_point,
      NormalizeMountPointPath(mount_point),
  };
  std::ifstream input("/proc/self/mounts");
  if (!input.is_open()) {
    return std::nullopt;
  }

  std::string source;
  std::string target;
  std::string fs_type;
  while (input >> source >> target >> fs_type) {
    std::string rest_of_line;
    std::getline(input, rest_of_line);
    for (const auto& candidate : candidates) {
      if (!candidate.empty() && target == candidate) {
        return source;
      }
    }
  }
  return std::nullopt;
}

std::uintmax_t HostdDiskRuntimeSupport::RequestedImageSizeBytes(int size_gb) {
  return static_cast<std::uintmax_t>(std::max(size_gb, 1)) * 1024ULL * 1024ULL * 1024ULL;
}

bool HostdDiskRuntimeSupport::ImageRequiresGrowth(
    std::uintmax_t current_size_bytes,
    int requested_size_gb) {
  return current_size_bytes < RequestedImageSizeBytes(requested_size_gb);
}

bool HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(
    const std::filesystem::path& path) {
  if (!std::filesystem::exists(path)) {
    return false;
  }
  if (!std::filesystem::is_directory(path)) {
    return true;
  }
  return std::ranges::any_of(
      std::filesystem::directory_iterator(path),
      [](const auto& entry) {
        return entry.path().filename() != ".naim-disk-info" ||
               !entry.is_regular_file();
      });
}

bool HostdDiskRuntimeSupport::IsManagedDiskMountCandidate(
    const std::string& source,
    const std::string& mount_point,
    const std::optional<std::string>& runtime_root) const {
  std::error_code marker_error;
  const bool marker_exists = std::filesystem::exists(
      std::filesystem::path(mount_point) / ".naim-disk-info",
      marker_error);
  return source.rfind("/dev/loop", 0) == 0 &&
         IsUnderRoot(mount_point, runtime_root) &&
         marker_exists && !marker_error;
}

ManagedDiskTrimResult HostdDiskRuntimeSupport::TrimManagedDisks(
    const std::optional<std::string>& runtime_root) const {
  ManagedDiskTrimResult result;
#if defined(__linux__)
  if (!HostCanManageRealDisks() || !runtime_root.has_value()) {
    return result;
  }

  std::ifstream mounts("/proc/self/mounts");
  if (!mounts.is_open()) {
    result.failed = 1;
    return result;
  }

  std::string source;
  std::string mount_point;
  std::string filesystem_type;
  while (mounts >> source >> mount_point >> filesystem_type) {
    std::string rest_of_line;
    std::getline(mounts, rest_of_line);
    const std::string decoded_source = DecodeProcMountField(source);
    const std::string decoded_mount_point = DecodeProcMountField(mount_point);
    if (!IsManagedDiskMountCandidate(
            decoded_source, decoded_mount_point, runtime_root)) {
      continue;
    }
    ++result.candidates;

    const int descriptor =
        ::open(decoded_mount_point.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    if (descriptor < 0) {
      ++result.failed;
      continue;
    }

    fstrim_range range{};
    range.start = 0;
    range.len = std::numeric_limits<std::uint64_t>::max();
    range.minlen = 0;
    if (::ioctl(descriptor, FITRIM, &range) == 0) {
      ++result.trimmed;
      result.bytes += range.len;
    } else if (errno == EOPNOTSUPP || errno == ENOTTY) {
      ++result.unsupported;
    } else {
      ++result.failed;
    }
    ::close(descriptor);
  }
#else
  (void)runtime_root;
#endif
  return result;
}

bool HostdDiskRuntimeSupport::TryCreateDiskImage(const std::string& image_path) const {
#if defined(__linux__)
  const auto parent = std::filesystem::path(image_path).parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent);
  }
  const int descriptor =
      ::open(image_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
  if (descriptor >= 0) {
    ::close(descriptor);
    return true;
  }
  if (errno == EEXIST) {
    return false;
  }
  throw std::runtime_error("failed to create disk image '" + image_path + "'");
#else
  throw std::runtime_error("managed disk image creation needs Linux: " + image_path);
#endif
}

void HostdDiskRuntimeSupport::RequireKnownFilesystemForExistingImage(
    const std::string& image_path,
    const std::string& filesystem_type,
    bool image_created) {
  if (filesystem_type.empty() && !image_created) {
    throw std::runtime_error(
        "cannot detect a filesystem on existing disk image '" + image_path +
        "'; check or recover the image before applying the plane again");
  }
}

bool HostdDiskRuntimeSupport::IsSharedManagedDiskImagePath(
    const std::string& image_path) const {
  return image_path.find("/disk-images/") != std::string::npos &&
         image_path.find("/shared/") != std::string::npos;
}

naim::DiskRuntimeState HostdDiskRuntimeSupport::BuildDiskRuntimeState(
    const naim::DiskSpec& disk,
    const std::string& runtime_state,
    const std::string& status_message) const {
  naim::DiskRuntimeState state;
  state.disk_name = disk.name;
  state.plane_name = disk.plane_name;
  state.node_name = disk.node_name;
  state.filesystem_type = "directory";
  state.mount_point = disk.host_path;
  state.runtime_state = runtime_state;
  state.status_message = status_message;
  return state;
}

void HostdDiskRuntimeSupport::ReconcileExt4Capacity(
    const std::string& device_path,
    bool mounted,
    const std::string& image_path) const {
  // e2fsck exit codes 0 and 1 mean a clean or a repaired filesystem.
  if (!mounted &&
      !command_support_.RunCommandOk(
          "/usr/sbin/e2fsck -f -p " + command_support_.ShellQuote(device_path) +
          " >/dev/null 2>&1; status=$?; "
          "[ \"$status\" -eq 0 ] || [ \"$status\" -eq 1 ]")) {
    throw std::runtime_error(
        "failed to repair ext4 journal for managed disk image '" + image_path + "'");
  }
  if (!command_support_.RunCommandOk(
          "/usr/sbin/resize2fs " + command_support_.ShellQuote(device_path) +
          " >/dev/null 2>&1")) {
    throw std::runtime_error(
        "failed to reconcile ext4 capacity for managed disk image '" + image_path + "'");
  }
}

naim::DiskRuntimeState HostdDiskRuntimeSupport::EnsureRealDiskMount(
    const naim::DiskSpec& disk,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    bool allow_image_creation) const {
  naim::DiskRuntimeState runtime_state;
  runtime_state.disk_name = disk.name;
  runtime_state.plane_name = disk.plane_name;
  runtime_state.node_name = disk.node_name;
  runtime_state.image_path = ManagedDiskImagePath(disk, storage_root, runtime_root);
  runtime_state.mount_point = disk.host_path;

  std::filesystem::create_directories(runtime_state.mount_point);
  if (!IsPathMounted(runtime_state.mount_point) &&
      DirectoryHasManagedDiskPayload(runtime_state.mount_point)) {
    throw std::runtime_error(
        "refusing to mount managed disk over non-empty directory '" +
        runtime_state.mount_point +
        "'; migrate or remove the directory-backed payload first");
  }

  // Only the call that created the image may format it.
  const bool image_created = allow_image_creation && TryCreateDiskImage(runtime_state.image_path);
  if (image_created) {
    std::filesystem::resize_file(runtime_state.image_path, RequestedImageSizeBytes(disk.size_gb));
  }
  runtime_state.runtime_state = "image-created";

  runtime_state.loop_device = RequireLoopDeviceForImage(runtime_state.image_path);
  runtime_state.attached_at = "attached";
  runtime_state.runtime_state = "attached";

  runtime_state.filesystem_type = DetectFilesystemTypeForDevice(runtime_state.loop_device);
  if (runtime_state.filesystem_type.empty() && !image_created &&
      disk.kind == naim::DiskKind::PlaneShared) {
    for (int attempt = 0; attempt < 15; ++attempt) {
      std::this_thread::sleep_for(std::chrono::seconds(2));
      runtime_state.filesystem_type = DetectFilesystemTypeForDevice(runtime_state.loop_device);
      if (!runtime_state.filesystem_type.empty()) {
        break;
      }
    }
  }
  RequireKnownFilesystemForExistingImage(
      runtime_state.image_path, runtime_state.filesystem_type, image_created);
  if (runtime_state.filesystem_type.empty()) {
    if (!command_support_.RunCommandOk(
            "/usr/sbin/mkfs.ext4 -F " +
            command_support_.ShellQuote(runtime_state.loop_device) +
            " >/dev/null 2>&1")) {
      throw std::runtime_error(
          "failed to format disk image '" + runtime_state.image_path + "'");
    }
    runtime_state.filesystem_type = "ext4";
  } else if (!image_created && runtime_state.filesystem_type == "ext4") {
    if (ImageRequiresGrowth(std::filesystem::file_size(runtime_state.image_path), disk.size_gb)) {
      std::filesystem::resize_file(runtime_state.image_path, RequestedImageSizeBytes(disk.size_gb));
    }
    // These commands are idempotent. They also repair images enlarged by older
    // hostd versions without updating the loop capacity or ext4 filesystem.
    if (!command_support_.RunCommandOk(
            "/usr/sbin/losetup -c " +
            command_support_.ShellQuote(runtime_state.loop_device) +
            " >/dev/null 2>&1")) {
      throw std::runtime_error(
          "failed to refresh loop capacity for managed disk image '" +
          runtime_state.image_path + "'");
    }
    ReconcileExt4Capacity(
        runtime_state.loop_device,
        IsPathMounted(runtime_state.mount_point),
        runtime_state.image_path);
  } else if (!image_created &&
             ImageRequiresGrowth(std::filesystem::file_size(runtime_state.image_path),
                                 disk.size_gb)) {
    throw std::runtime_error(
        "cannot grow unsupported managed disk filesystem '" +
        runtime_state.filesystem_type + "'");
  }
  runtime_state.runtime_state = "formatted";

  if (IsPathMounted(runtime_state.mount_point)) {
    const auto current_source = CurrentMountSource(runtime_state.mount_point);
    if (!current_source.has_value() || *current_source != runtime_state.loop_device) {
      throw std::runtime_error(
          "mount point '" + runtime_state.mount_point +
          "' is already mounted by a different source");
    }
  } else {
    SetMountPointImmutable(runtime_state.mount_point, true);
    const std::string mount_command =
        "/usr/bin/mount " + command_support_.ShellQuote(runtime_state.loop_device) + " " +
        command_support_.ShellQuote(runtime_state.mount_point) + " >/dev/null 2>&1";
    bool mounted = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
      if (command_support_.RunCommandOk(mount_command)) {
        mounted = true;
        break;
      }
      const auto current_source = CurrentMountSource(runtime_state.mount_point);
      if (IsPathMounted(runtime_state.mount_point) &&
          current_source.has_value() &&
          *current_source == runtime_state.loop_device) {
        mounted = true;
        break;
      }
      if (attempt < 4) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
    }
    if (!mounted) {
      throw std::runtime_error(
          "failed to mount loop device '" + runtime_state.loop_device +
          "' at '" + runtime_state.mount_point + "'");
    }
  }

  file_support_.WriteTextFile(
      (std::filesystem::path(runtime_state.mount_point) / ".naim-disk-info").string(),
      "disk=" + disk.name + "@" + disk.node_name + "\nmanaged_by=naim-hostd\nrealized=mounted\n");
  runtime_state.mounted_at = "mounted";
  runtime_state.runtime_state = "mounted";
  runtime_state.status_message = "real mounted disk lifecycle applied by hostd";
  return runtime_state;
}

naim::DiskRuntimeState HostdDiskRuntimeSupport::InspectRealDiskRuntime(
    const naim::DiskSpec& disk,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  naim::DiskRuntimeState runtime_state;
  runtime_state.disk_name = disk.name;
  runtime_state.plane_name = disk.plane_name;
  runtime_state.node_name = disk.node_name;
  runtime_state.image_path = ManagedDiskImagePath(disk, storage_root, runtime_root);
  runtime_state.mount_point = disk.host_path;

  const bool image_exists = std::filesystem::exists(runtime_state.image_path);
  const bool mounted = IsPathMounted(runtime_state.mount_point);
  const auto mount_source =
      mounted ? CurrentMountSource(runtime_state.mount_point) : std::nullopt;
  auto loop_device =
      image_exists ? DetectExistingLoopDevice(runtime_state.image_path) : std::nullopt;
  if (!loop_device.has_value() && image_exists && mount_source.has_value() &&
      LoopDeviceBacksImage(*mount_source, runtime_state.image_path)) {
    loop_device = mount_source;
  }

  if (loop_device.has_value()) {
    runtime_state.loop_device = *loop_device;
    runtime_state.filesystem_type = DetectFilesystemTypeForDevice(*loop_device);
  }

  if (mounted) {
    runtime_state.mounted_at = "mounted";
  }
  if (loop_device.has_value()) {
    runtime_state.attached_at = "attached";
  }

  if (mounted &&
      (!loop_device.has_value() || !mount_source.has_value() || *mount_source != *loop_device)) {
    runtime_state.runtime_state = "drifted";
    runtime_state.status_message = "mount exists but does not match managed loop device";
    return runtime_state;
  }
  if (mounted && loop_device.has_value()) {
    runtime_state.runtime_state = "mounted";
    runtime_state.status_message = "real mounted disk runtime verified by hostd";
    return runtime_state;
  }
  if (loop_device.has_value() && !runtime_state.filesystem_type.empty()) {
    runtime_state.runtime_state = "formatted";
    runtime_state.status_message = "loop device attached but mount missing";
    return runtime_state;
  }
  if (loop_device.has_value()) {
    runtime_state.runtime_state = "attached";
    runtime_state.status_message = "loop device attached";
    return runtime_state;
  }
  if (image_exists) {
    runtime_state.runtime_state = "image-created";
    runtime_state.status_message = "disk image exists but is not attached";
    return runtime_state;
  }
  runtime_state.runtime_state = "missing";
  runtime_state.status_message = "managed disk artifacts missing";
  return runtime_state;
}

std::optional<naim::DiskSpec> HostdDiskRuntimeSupport::FindDiskInStateByKey(
    const std::optional<naim::DesiredState>& state,
    const std::string& disk_key) const {
  if (!state.has_value()) {
    return std::nullopt;
  }
  for (const auto& disk : state->disks) {
    if (disk.name + "@" + disk.node_name == disk_key) {
      return disk;
    }
  }
  return std::nullopt;
}

std::pair<std::string, std::string> HostdDiskRuntimeSupport::SplitDiskKey(
    const std::string& disk_key) const {
  const auto at = disk_key.find('@');
  if (at == std::string::npos) {
    return {disk_key, ""};
  }
  return {disk_key.substr(0, at), disk_key.substr(at + 1)};
}

naim::DiskRuntimeState HostdDiskRuntimeSupport::EnsureDesiredDiskRuntimeState(
    const naim::DiskSpec& disk,
    const std::string& disk_key,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  if (HostCanManageRealDisks()) {
    const auto inspected_state = InspectRealDiskRuntime(disk, storage_root, runtime_root);
    if (inspected_state.runtime_state == "mounted") {
      // A valid mount may still expose an older filesystem capacity after a
      // desired-size update, so mounted managed disks also pass through the
      // idempotent capacity reconciliation.
      return EnsureRealDiskMount(disk, storage_root, runtime_root);
    }
    if (inspected_state.runtime_state == "drifted") {
      throw std::runtime_error(
          "managed disk drift detected for '" + disk_key + "': " +
          inspected_state.status_message);
    }
    return EnsureRealDiskMount(disk, storage_root, runtime_root);
  }

  ValidateDiskImageNamespace(disk.storage_namespace);
  EnsureDiskDirectory(disk.host_path, disk_key);
  return BuildDiskRuntimeState(
      disk,
      "directory-backed-fallback",
      "real disk lifecycle unavailable; hostd is not running with root privileges");
}

void HostdDiskRuntimeSupport::PersistDiskRuntimeStateForDesiredDisks(
    HostdBackend* backend,
    const naim::DesiredState& desired_node_state,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& status_message) const {
  if (backend == nullptr) {
    return;
  }
  for (const auto& disk : desired_node_state.disks) {
    auto realized_state =
        EnsureDesiredDiskRuntimeState(
            disk,
            disk.name + "@" + disk.node_name,
            storage_root,
            runtime_root);
    realized_state.status_message = status_message;
    backend->UpsertDiskRuntimeState(realized_state);
  }
}

void HostdDiskRuntimeSupport::EnsureDesiredDisksReady(
    HostdBackend* backend,
    const naim::DesiredState& desired_node_state,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  for (const auto& disk : desired_node_state.disks) {
    const auto realized_state =
        EnsureDesiredDiskRuntimeState(
            disk,
            disk.name + "@" + disk.node_name,
            storage_root,
            runtime_root);
    if (backend != nullptr) {
      backend->UpsertDiskRuntimeState(realized_state);
    }
  }
}

void HostdDiskRuntimeSupport::PersistDiskRuntimeStateForRemovedDisks(
    HostdBackend* backend,
    const std::optional<naim::DesiredState>& previous_state,
    const naim::NodeExecutionPlan& execution_plan) const {
  if (backend == nullptr) {
    return;
  }
  for (const auto& operation : execution_plan.operations) {
    if (operation.kind != naim::HostOperationKind::RemoveDisk) {
      continue;
    }
    const auto [disk_name, disk_node_name] = SplitDiskKey(operation.target);
    const auto existing_state = backend->LoadDiskRuntimeState(disk_name, disk_node_name);
    if (existing_state.has_value() && existing_state->runtime_state == "removed") {
      continue;
    }
    const auto removed_disk = FindDiskInStateByKey(previous_state, operation.target);
    if (!removed_disk.has_value()) {
      continue;
    }
    auto runtime_state =
        BuildDiskRuntimeState(*removed_disk, "removed", "runtime path removed by hostd");
    runtime_state.filesystem_type = "";
    runtime_state.mount_point = operation.details;
    backend->UpsertDiskRuntimeState(runtime_state);
  }
}

void HostdDiskRuntimeSupport::RemoveRealDiskMount(
    const naim::DiskRuntimeState& runtime_state,
    const std::optional<std::string>& runtime_root) const {
  std::optional<std::string> mounted_source;
  if (!runtime_state.mount_point.empty() && IsPathMounted(runtime_state.mount_point)) {
    mounted_source = CurrentMountSource(runtime_state.mount_point);
    if (!command_support_.RunCommandOk(
            "/usr/bin/umount " + command_support_.ShellQuote(runtime_state.mount_point) +
            " >/dev/null 2>&1")) {
      throw std::runtime_error(
          "failed to unmount managed disk at '" + runtime_state.mount_point + "'");
    }
  }

  std::optional<std::string> loop_device = runtime_state.loop_device;
  if (!loop_device.has_value() || loop_device->empty()) {
    if (mounted_source.has_value() && mounted_source->rfind("/dev/loop", 0) == 0) {
      loop_device = mounted_source;
    }
  }

  if (loop_device.has_value() && !loop_device->empty()) {
    if (!runtime_state.image_path.empty()) {
      const auto still_attached = DetectExistingLoopDevice(runtime_state.image_path);
      if (still_attached.has_value()) {
        loop_device = still_attached;
      }
    }
    if (loop_device.has_value() && !loop_device->empty()) {
      if (!command_support_.RunCommandOk(
              "/usr/sbin/losetup -d " + command_support_.ShellQuote(*loop_device) +
              " >/dev/null 2>&1")) {
        const bool loop_device_missing = !std::filesystem::exists(*loop_device);
        const auto still_attached =
            runtime_state.image_path.empty()
                ? std::nullopt
                : DetectExistingLoopDevice(runtime_state.image_path);
        const bool shared_loop_can_remain =
            IsSharedManagedDiskImagePath(runtime_state.image_path) &&
            still_attached.has_value() &&
            !runtime_state.mount_point.empty() &&
            !IsPathMounted(runtime_state.mount_point);
        if (loop_device_missing || !still_attached.has_value()) {
          loop_device.reset();
        } else if (!shared_loop_can_remain) {
          throw std::runtime_error(
              "failed to detach loop device '" + *loop_device + "'");
        }
      }
    }
  }

  if (!runtime_state.mount_point.empty()) {
    if (!IsPathMounted(runtime_state.mount_point)) {
      SetMountPointImmutable(runtime_state.mount_point, false);
    }
    RemoveDiskDirectory(runtime_state.mount_point, runtime_root);
  }
}

std::string HostdDiskRuntimeSupport::MovedPayloadPath(
    const std::string& mount_point,
    const std::string& moved_payload_suffix) {
  std::string path = mount_point;
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  return path + ".unmounted-" + moved_payload_suffix;
}

void HostdDiskRuntimeSupport::SetMountPointImmutable(
    const std::string& mount_point,
    const bool immutable) const {
#if defined(__linux__)
  const int descriptor = ::open(
      mount_point.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    return;
  }
  int flags = 0;
  if (::ioctl(descriptor, FS_IOC_GETFLAGS, &flags) == 0) {
    const int wanted = immutable ? (flags | FS_IMMUTABLE_FL) : (flags & ~FS_IMMUTABLE_FL);
    if (wanted != flags && ::ioctl(descriptor, FS_IOC_SETFLAGS, &wanted) != 0) {
      std::cerr << "[hostd] cannot " << (immutable ? "set" : "clear")
                << " the immutable flag of mount point '" << mount_point
                << "': errno=" << errno << "\n";
    }
  }
  ::close(descriptor);
#else
  static_cast<void>(mount_point);
  static_cast<void>(immutable);
#endif
}

ManagedDiskRestoreResult HostdDiskRuntimeSupport::RestoreDiskAfterHostRestart(
    const naim::DiskSpec& disk,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& moved_payload_suffix) const {
  ManagedDiskRestoreResult result;
  if (!HostCanManageRealDisks()) {
    ValidateDiskImageNamespace(disk.storage_namespace);
    EnsureDiskDirectory(disk.host_path, disk.name + "@" + disk.node_name);
    result.runtime_state = BuildDiskRuntimeState(
        disk,
        "directory-backed-fallback",
        "real disk lifecycle unavailable; hostd is not running with root privileges");
    return result;
  }
  const auto inspected = InspectRealDiskRuntime(disk, storage_root, runtime_root);
  if (inspected.runtime_state == "mounted") {
    result.runtime_state = inspected;
    result.runtime_state.status_message = "disk runtime verified after host start";
    return result;
  }
  if (inspected.runtime_state == "drifted" || inspected.runtime_state == "missing") {
    throw std::runtime_error(
        "managed disk '" + disk.name + "@" + disk.node_name +
        "' cannot be restored: " + inspected.status_message);
  }
  // The normal mount path makes and formats an image when it finds none. A
  // restore must only mount the data that exists.
  const auto image_path = ManagedDiskImagePath(disk, storage_root, runtime_root);
  if (!std::filesystem::is_regular_file(image_path) ||
      DetectFilesystemTypeForDevice(image_path).empty()) {
    throw std::runtime_error(
        "managed disk '" + disk.name + "@" + disk.node_name + "' cannot be restored: image '" +
        image_path + "' is missing or has no file system");
  }
  if (DirectoryHasManagedDiskPayload(disk.host_path)) {
    result.moved_payload_path = MovedPayloadPath(disk.host_path, moved_payload_suffix);
    if (std::filesystem::exists(result.moved_payload_path)) {
      throw std::runtime_error(
          "cannot move the payload of unmounted disk '" + disk.host_path +
          "': '" + result.moved_payload_path + "' exists");
    }
    std::filesystem::rename(disk.host_path, result.moved_payload_path);
    std::filesystem::create_directories(disk.host_path);
  }
  result.runtime_state = EnsureRealDiskMount(disk, storage_root, runtime_root, false);
  result.runtime_state.status_message = "disk mounted again after host start";
  result.remounted = true;
  return result;
}

}  // namespace naim::hostd
