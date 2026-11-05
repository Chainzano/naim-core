#include "naim/execution/task_files.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/workspace_file_protocol.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdexcept>
#include <utility>
#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace naim::execution {
namespace {
#if !defined(_WIN32)
bool same_file_state(const struct stat &before, const struct stat &after) {
#if defined(__APPLE__)
  const bool same_time =
      before.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec &&
      before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec &&
      before.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec &&
      before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
  const bool same_time = before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
                         before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
                         before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
                         before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
  return same_time && before.st_dev == after.st_dev &&
         before.st_ino == after.st_ino && before.st_size == after.st_size &&
         before.st_mode == after.st_mode;
}
std::string private_nonce() {
  std::array<unsigned char, 16> bytes;
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
    throw std::runtime_error("Native file entropy is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string value;
  value.reserve(bytes.size() * 2);
  for (const auto byte : bytes) {
    value.push_back(hex[byte >> 4]);
    value.push_back(hex[byte & 15]);
  }
  return value;
}
using detail::TaskFileDescriptor;
std::string root_identity(int descriptor) {
#if defined(__linux__) && !defined(__ANDROID__)
  struct statx metadata{};
  if (::statx(descriptor, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW,
              STATX_INO | STATX_BTIME | STATX_TYPE, &metadata) != 0 ||
      (metadata.stx_mask & STATX_BTIME) == 0 || !S_ISDIR(metadata.stx_mode))
    throw std::runtime_error(
        "The source filesystem has no stable root identity");
  const auto value = Json::array(
      {metadata.stx_dev_major, metadata.stx_dev_minor, metadata.stx_ino,
       metadata.stx_btime.tv_sec, metadata.stx_btime.tv_nsec});
#elif defined(__APPLE__)
  struct stat metadata{};
  if (::fstat(descriptor, &metadata) != 0 || !S_ISDIR(metadata.st_mode))
    throw std::runtime_error("The source root descriptor is unavailable");
  const auto value = Json::array({static_cast<std::uint64_t>(metadata.st_dev),
                                  static_cast<std::uint64_t>(metadata.st_ino),
                                  metadata.st_birthtimespec.tv_sec,
                                  metadata.st_birthtimespec.tv_nsec});
#else
  (void)descriptor;
  throw std::runtime_error(
      "Stable source root identity is unavailable on this host");
  const Json value;
#endif
  return workspace_file_content_sha256(value.dump());
}
void check_root_identity(int descriptor, const TaskFilePolicy &policy) {
  if (policy.expected_root_identity &&
      root_identity(descriptor) != *policy.expected_root_identity)
    throw std::runtime_error("The selected source folder was replaced");
}
struct Parent {
  TaskFileDescriptor directory;
  std::string name;
};
struct DirectoryCloser {
  void operator()(DIR *directory) const noexcept { ::closedir(directory); }
};
void validate_paths(const std::filesystem::path &root,
                    const std::filesystem::path &target) {
  if (root.native().find(std::filesystem::path::value_type{}) !=
          std::string::npos ||
      target.native().find(std::filesystem::path::value_type{}) !=
          std::string::npos)
    throw std::runtime_error("A task file path cannot contain a null byte");
}

bool within(const std::filesystem::path &path,
            const std::filesystem::path &parent) {
  const auto relative = path.lexically_relative(parent);
  return path == parent ||
         (!relative.empty() && !relative.is_absolute() &&
          std::none_of(relative.begin(), relative.end(),
                       [](const auto &part) { return part == ".."; }));
}
void protect_path(const std::filesystem::path &path,
                  const TaskFilePolicy &policy) {
  for (const auto &secret : policy.protected_paths) {
    if (!secret.empty() && within(path.lexically_normal(),
                                  std::filesystem::weakly_canonical(secret)))
      throw std::runtime_error(
          "Head credentials and control state are not task files");
  }
}
void protect_directory(const std::filesystem::path &root,
                       const std::filesystem::path &target,
                       const TaskFilePolicy &policy) {
  const auto selected =
      (std::filesystem::weakly_canonical(root) / target).lexically_normal();
  for (const auto &protected_path : policy.protected_paths)
    if (!protected_path.empty() &&
        within(std::filesystem::weakly_canonical(protected_path), selected))
      throw std::runtime_error("A folder that contains private owner state "
                               "cannot be moved or removed");
}
void protect_identity(const struct stat &metadata,
                      const TaskFilePolicy &policy) {
  for (const auto &path : policy.protected_paths) {
    struct stat secret{};
    if (!path.empty() && ::stat(path.c_str(), &secret) == 0 &&
        secret.st_dev == metadata.st_dev && secret.st_ino == metadata.st_ino)
      throw std::runtime_error(
          "Head credentials and control state are not task files");
  }
}
Parent parent_directory(const std::filesystem::path &root,
                        const std::filesystem::path &target,
                        const TaskFilePolicy &policy, bool create,
                        bool missing_ok = false) {
  validate_paths(root, target);
  const auto admitted = std::filesystem::weakly_canonical(root);
  const auto absolute = target.is_absolute()
                            ? target.lexically_normal()
                            : (admitted / target).lexically_normal();
  protect_path(absolute, policy);
  const auto relative = absolute.lexically_relative(admitted);
  if (relative.empty() || relative == "." || relative.is_absolute())
    throw std::runtime_error("A task file must be inside its admitted folder");
  for (const auto &component : relative) {
    if (component == ".." || component.empty())
      throw std::runtime_error("A task file cannot leave its admitted folder");
  }
  TaskFileDescriptor directory(::open(
      admitted.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.value < 0)
    throw std::runtime_error("The admitted task folder is unavailable");
  check_root_identity(directory.value, policy);
  struct stat admitted_metadata{};
  if (::fstat(directory.value, &admitted_metadata) != 0)
    throw std::runtime_error("The admitted task folder is unavailable");
  protect_identity(admitted_metadata, policy);
  for (const auto &component : relative.parent_path()) {
    if (component == "." || component.empty())
      continue;
    if (create &&
        ::faccessat(directory.value, component.c_str(), F_OK,
                    AT_SYMLINK_NOFOLLOW) != 0 &&
        errno == ENOENT) {
      if (policy.before_effect)
        policy.before_effect();
      const auto created = ::mkdirat(directory.value, component.c_str(), 0700);
      if (created < 0 && errno != EEXIST)
        throw std::runtime_error("The task folder could not be created");
      if (created == 0 && ::fsync(directory.value) != 0)
        throw std::runtime_error("The task folder could not be committed");
    }
    TaskFileDescriptor next(
        ::openat(directory.value, component.c_str(),
                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (next.value < 0) {
      if (missing_ok && errno == ENOENT)
        return {TaskFileDescriptor{}, {}};
      throw std::runtime_error(
          "A task folder is unavailable or is a symbolic link");
    }
    struct stat metadata{};
    if (::fstat(next.value, &metadata) != 0)
      throw std::runtime_error("The task folder could not be checked");
    protect_identity(metadata, policy);
    directory = std::move(next);
  }
  return {std::move(directory), relative.filename().string()};
}

void protect_inode(const struct stat &metadata, const TaskFilePolicy &policy) {
  if (!S_ISREG(metadata.st_mode))
    throw std::runtime_error("A task file must be a regular file");
  if (metadata.st_nlink > 1 && !policy.allow_hard_links)
    throw std::runtime_error(
        "A task file hard link requires an explicit resource grant");
  protect_identity(metadata, policy);
}
void protect_target(const Parent &parent, const TaskFilePolicy &policy) {
  struct stat metadata{};
  if (::fstatat(parent.directory.value, parent.name.c_str(), &metadata,
                AT_SYMLINK_NOFOLLOW) == 0)
    protect_inode(metadata, policy);
  else if (errno != ENOENT)
    throw std::runtime_error("The task file could not be checked");
}
#endif
} // namespace

std::string TaskFile::RootIdentity(const std::filesystem::path &root) {
#if !defined(_WIN32)
  validate_paths(root, {});
  TaskFileDescriptor directory(
      ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.value < 0)
    throw std::runtime_error(
        "The selected source folder is unavailable or is a symbolic link");
  return root_identity(directory.value);
#else
  (void)root;
  throw std::runtime_error(
      "Native source root identity is unavailable on this platform");
#endif
}

TaskFile::TaskFile(const std::filesystem::path &root,
                   const std::filesystem::path &target,
                   const TaskFilePolicy &policy)
    : cancellation_(policy.cancellation),
      cancellation_probe_(policy.cancellation_probe) {
#if !defined(_WIN32)
  const auto parent = parent_directory(root, target, policy, false);
  TaskFileDescriptor file(
      ::openat(parent.directory.value, parent.name.c_str(),
               O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
  struct stat metadata{};
  if (file.value < 0 || ::fstat(file.value, &metadata) != 0)
    throw std::runtime_error(
        "The task file is unavailable or is a symbolic link");
  protect_inode(metadata, policy);
  descriptor_ = std::exchange(file.value, -1);
#else
  (void)root;
  (void)target;
  (void)policy;
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
TaskFile::~TaskFile() {
#if !defined(_WIN32)
  if (descriptor_ >= 0)
    ::close(descriptor_);
#endif
}
int TaskFile::duplicate_descriptor() const {
  const auto descriptor = ::fcntl(descriptor_, F_DUPFD_CLOEXEC, 0);
  if (descriptor < 0 || ::lseek(descriptor, 0, SEEK_SET) < 0) {
    if (descriptor >= 0)
      ::close(descriptor);
    throw std::runtime_error("The pinned file descriptor could not be copied");
  }
  return descriptor;
}
std::filesystem::path TaskFile::descriptor_path() const {
#if !defined(_WIN32)
  if (::lseek(descriptor_, 0, SEEK_SET) < 0)
    throw std::runtime_error("The task file could not be rewound");
#endif
#if defined(__linux__)
  return "/proc/self/fd/" + std::to_string(descriptor_);
#elif defined(__APPLE__)
  return "/dev/fd/" + std::to_string(descriptor_);
#else
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
std::uintmax_t TaskFile::size() const {
#if !defined(_WIN32)
  struct stat metadata{};
  if (::fstat(descriptor_, &metadata) != 0 || metadata.st_size < 0)
    throw std::runtime_error("The task file size is unavailable");
  return static_cast<std::uintmax_t>(metadata.st_size);
#else
  return 0;
#endif
}
std::string TaskFile::read_bytes(std::uintmax_t max_bytes) const {
#if !defined(_WIN32)
  if ((cancellation_.stop_requested() ||
       (cancellation_probe_ && cancellation_probe_())))
    throw std::runtime_error("The file action was stopped");
  struct stat before{};
  if (::fstat(descriptor_, &before) != 0 || before.st_size < 0)
    throw std::runtime_error("The task file size is unavailable");
  const auto expected = static_cast<std::uintmax_t>(before.st_size);
  if (expected > max_bytes ||
      expected > std::numeric_limits<std::size_t>::max())
    throw std::runtime_error("The task file exceeds the read limit");
  std::string bytes(static_cast<std::size_t>(expected), '\0');
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    if ((cancellation_.stop_requested() ||
         (cancellation_probe_ && cancellation_probe_())))
      throw std::runtime_error("The file action was stopped");
    const auto count =
        ::pread(descriptor_, bytes.data() + offset,
                std::min<std::size_t>(65536, bytes.size() - offset),
                static_cast<off_t>(offset));
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      throw std::runtime_error("The task file changed during the read");
    offset += static_cast<std::size_t>(count);
  }
  struct stat after{};
  if (::fstat(descriptor_, &after) != 0 || before.st_size != after.st_size)
    throw std::runtime_error("The task file changed during the read");
#if defined(__APPLE__)
  const bool changed =
      before.st_mtimespec.tv_sec != after.st_mtimespec.tv_sec ||
      before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec ||
      before.st_ctimespec.tv_sec != after.st_ctimespec.tv_sec ||
      before.st_ctimespec.tv_nsec != after.st_ctimespec.tv_nsec;
#else
  const bool changed = before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
                       before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
                       before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
                       before.st_ctim.tv_nsec != after.st_ctim.tv_nsec;
#endif
  if (changed)
    throw std::runtime_error("The task file changed during the read");
  return bytes;
#else
  (void)max_bytes;
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
unsigned TaskFile::mode() const {
#if !defined(_WIN32)
  struct stat metadata{};
  if (::fstat(descriptor_, &metadata) != 0)
    throw std::runtime_error("The pinned file metadata is unavailable");
  return metadata.st_mode & 0777;
#else
  throw std::runtime_error(
      "Native task file metadata is unavailable on this platform");
#endif
}
std::string TaskFile::content_sha256(std::uintmax_t max_bytes) const {
#if !defined(_WIN32)
  struct stat before{};
  if (::fstat(descriptor_, &before) != 0 || before.st_size < 0 ||
      static_cast<std::uintmax_t>(before.st_size) > max_bytes)
    throw std::runtime_error("The pinned file exceeds the read policy");
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),
                                                               EVP_MD_CTX_free);
  if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("File checksum setup failed");
  std::uintmax_t offset = 0;
  char bytes[65536];
  while (offset < static_cast<std::uintmax_t>(before.st_size)) {
    if ((cancellation_.stop_requested() ||
         (cancellation_probe_ && cancellation_probe_())))
      throw std::runtime_error("The file action was stopped");
    const auto count = ::pread(
        descriptor_, bytes,
        std::min<std::uintmax_t>(sizeof(bytes), before.st_size - offset),
        static_cast<off_t>(offset));
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0 || EVP_DigestUpdate(hash.get(), bytes, count) != 1)
      throw std::runtime_error(
          "The task file changed during checksum creation");
    offset += count;
  }
  struct stat after{};
  if (::fstat(descriptor_, &after) != 0 || !same_file_state(before, after))
    throw std::runtime_error("The task file changed during checksum creation");
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned length = 0;
  if (EVP_DigestFinal_ex(hash.get(), digest, &length) != 1 || length != 32)
    throw std::runtime_error("File checksum creation failed");
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (unsigned i = 0; i < length; ++i) {
    result += hex[digest[i] >> 4];
    result += hex[digest[i] & 15];
  }
  return result;
#else
  (void)max_bytes;
  throw std::runtime_error(
      "Native task file reads are unavailable on this platform");
#endif
}
void TaskFile::copy_to_private(const std::filesystem::path &destination,
                               std::uintmax_t max_bytes) const {
#if !defined(_WIN32)
  if ((cancellation_.stop_requested() ||
       (cancellation_probe_ && cancellation_probe_())))
    throw std::runtime_error("The file action was stopped");
  struct stat before{};
  if (::fstat(descriptor_, &before) != 0 || before.st_size < 0)
    throw std::runtime_error("The pinned task file metadata is unavailable");
  const auto expected = static_cast<std::uintmax_t>(before.st_size);
  if (expected > max_bytes)
    throw std::runtime_error("The task file exceeds the checkpoint limit");
  std::ifstream source(descriptor_path(), std::ios::binary);
  if (!source)
    throw std::runtime_error("The pinned task file could not be read");
  TaskFileDescriptor target(
      ::open(destination.c_str(),
             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (target.value < 0)
    throw std::runtime_error("The private checkpoint could not be created");
  try {
    char bytes[65536];
    std::uintmax_t copied = 0;
    while (source.read(bytes, sizeof(bytes)) || source.gcount() > 0) {
      if ((cancellation_.stop_requested() ||
           (cancellation_probe_ && cancellation_probe_())))
        throw std::runtime_error("The file action was stopped");
      const auto count = static_cast<std::size_t>(source.gcount());
      if (count > expected - copied)
        throw std::runtime_error(
            "The task file changed during checkpoint creation");
      std::size_t offset = 0;
      while (offset < count) {
        const auto written =
            ::write(target.value, bytes + offset, count - offset);
        if (written < 0 && errno == EINTR)
          continue;
        if (written <= 0)
          throw std::runtime_error(
              "The private checkpoint could not be written");
        offset += static_cast<std::size_t>(written);
      }
      copied += count;
    }
    if ((cancellation_.stop_requested() ||
         (cancellation_probe_ && cancellation_probe_())))
      throw std::runtime_error("The file action was stopped");
    struct stat metadata{};
    if (!source.eof() || copied != expected ||
        ::fstat(descriptor_, &metadata) != 0 ||
        !same_file_state(before, metadata) ||
        ::fchmod(target.value, before.st_mode & 0777) != 0 ||
        ::fsync(target.value) != 0)
      throw std::runtime_error(
          "The task file changed during checkpoint creation");
  } catch (...) {
    ::unlink(destination.c_str());
    throw;
  }
#else
  (void)destination;
  (void)max_bytes;
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
bool TaskFile::exists(const std::filesystem::path &root,
                      const std::filesystem::path &target,
                      const TaskFilePolicy &policy) {
#if !defined(_WIN32)
  const auto parent = parent_directory(root, target, policy, false, true);
  if (parent.directory.value < 0)
    return false;
  struct stat metadata{};
  if (::fstatat(parent.directory.value, parent.name.c_str(), &metadata,
                AT_SYMLINK_NOFOLLOW) == 0) {
    protect_inode(metadata, policy);
    return true;
  }
  if (errno == ENOENT)
    return false;
  throw std::runtime_error("The task file could not be checked");
#else
  (void)root;
  (void)target;
  (void)policy;
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
void TaskFile::write(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const std::string &content, const TaskFilePolicy &policy,
                     std::optional<unsigned> permissions) {
  if (permissions && *permissions > 0777)
    throw std::invalid_argument("File permissions cannot include special bits");
#if !defined(_WIN32)
  const auto parent = parent_directory(root, target, policy, true);
  protect_target(parent, policy);
  struct stat previous{};
  const auto mode = ::fstatat(parent.directory.value, parent.name.c_str(),
                              &previous, AT_SYMLINK_NOFOLLOW) == 0
                        ? previous.st_mode & 0777
                        : 0600;
  const auto temporary = ".maglev-write-" + private_nonce();
  TaskFileDescriptor file(
      ::openat(parent.directory.value, temporary.c_str(),
               O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (file.value < 0)
    throw std::runtime_error("The task file could not be prepared");
  try {
    std::size_t offset = 0;
    while (offset < content.size()) {
      if ((policy.cancellation.stop_requested() ||
           (policy.cancellation_probe && policy.cancellation_probe())))
        throw std::runtime_error("The file action was stopped");
      const auto count =
          ::write(file.value, content.data() + offset, content.size() - offset);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        throw std::runtime_error("The task file could not be written");
      offset += static_cast<std::size_t>(count);
    }
    if ((policy.cancellation.stop_requested() ||
         (policy.cancellation_probe && policy.cancellation_probe())))
      throw std::runtime_error("The file action was stopped");
    // Recheck the current leaf inode. Atomic replacement never follows it.
    protect_target(parent, policy);
    if (::fchmod(file.value, permissions.value_or(mode)) != 0 ||
        ::fsync(file.value) != 0)
      throw std::runtime_error("The task file could not be prepared");
    if (policy.before_effect)
      policy.before_effect();
    if (::renameat(parent.directory.value, temporary.c_str(),
                   parent.directory.value, parent.name.c_str()) != 0 ||
        ::fsync(parent.directory.value) != 0)
      throw std::runtime_error("The task file could not be committed");
  } catch (...) {
    ::unlinkat(parent.directory.value, temporary.c_str(), 0);
    throw;
  }
#else
  (void)root;
  (void)target;
  (void)content;
  (void)policy;
  throw std::runtime_error(
      "Native task file writes are unavailable on this platform");
#endif
}
void TaskFile::copy_from_private(const std::filesystem::path &root,
                                 const std::filesystem::path &target,
                                 const std::filesystem::path &source,
                                 const TaskFilePolicy &policy,
                                 std::uintmax_t max_bytes,
                                 std::optional<unsigned> permissions) {
#if !defined(_WIN32)
  const auto parent = parent_directory(root, target, policy, true);
  protect_target(parent, policy);
  TaskFileDescriptor input(
      ::open(source.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
  struct stat metadata{};
  if (input.value < 0 || ::fstat(input.value, &metadata) != 0 ||
      !S_ISREG(metadata.st_mode) || metadata.st_size < 0 ||
      static_cast<std::uintmax_t>(metadata.st_size) > max_bytes)
    throw std::runtime_error("The private checkpoint is unavailable");
  struct stat previous{};
  const auto mode = ::fstatat(parent.directory.value, parent.name.c_str(),
                              &previous, AT_SYMLINK_NOFOLLOW) == 0
                        ? previous.st_mode & 0777
                        : metadata.st_mode & 0777;
  if (permissions && (*permissions & ~0777U) != 0)
    throw std::invalid_argument(
        "File permissions contain unsupported mode bits");
  const auto temporary = ".maglev-write-" + private_nonce();
  TaskFileDescriptor output(
      ::openat(parent.directory.value, temporary.c_str(),
               O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (output.value < 0)
    throw std::runtime_error("The task file could not be prepared");
  try {
    char bytes[65536];
    std::uintmax_t copied = 0;
    for (;;) {
      if ((policy.cancellation.stop_requested() ||
           (policy.cancellation_probe && policy.cancellation_probe())))
        throw std::runtime_error("The file action was stopped");
      const auto count = ::read(input.value, bytes, sizeof(bytes));
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0)
        throw std::runtime_error("The private checkpoint could not be read");
      if (!count)
        break;
      if (static_cast<std::uintmax_t>(count) >
          static_cast<std::uintmax_t>(metadata.st_size) - copied)
        throw std::runtime_error("The private checkpoint changed");
      std::size_t offset = 0;
      while (offset < static_cast<std::size_t>(count)) {
        const auto written = ::write(output.value, bytes + offset,
                                     static_cast<std::size_t>(count) - offset);
        if (written < 0 && errno == EINTR)
          continue;
        if (written <= 0)
          throw std::runtime_error("The task file could not be written");
        offset += static_cast<std::size_t>(written);
      }
      copied += static_cast<std::uintmax_t>(count);
    }
    struct stat after{};
    if (copied != static_cast<std::uintmax_t>(metadata.st_size) ||
        ::fstat(input.value, &after) != 0 || !same_file_state(metadata, after))
      throw std::runtime_error("The private checkpoint changed");
    if ((policy.cancellation.stop_requested() ||
         (policy.cancellation_probe && policy.cancellation_probe())))
      throw std::runtime_error("The file action was stopped");
    protect_target(parent, policy);
    if (::fchmod(output.value, permissions.value_or(mode)) != 0 ||
        ::fsync(output.value) != 0)
      throw std::runtime_error("The task file could not be prepared");
    if (policy.before_effect)
      policy.before_effect();
    if (::renameat(parent.directory.value, temporary.c_str(),
                   parent.directory.value, parent.name.c_str()) != 0 ||
        ::fsync(parent.directory.value) != 0)
      throw std::runtime_error("The task file could not be committed");
  } catch (...) {
    ::unlinkat(parent.directory.value, temporary.c_str(), 0);
    throw;
  }
#else
  (void)root;
  (void)target;
  (void)source;
  (void)policy;
  (void)max_bytes;
  (void)permissions;
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
namespace {
void visit_entries_impl(const std::filesystem::path &root,
                        const std::filesystem::path &target,
                        const TaskFilePolicy &policy,
                        const TaskFile::EntryVisitor &visitor, bool detailed);
}
void TaskFile::visit(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const TaskFilePolicy &policy, const Visitor &visitor) {
  if (!visitor)
    throw std::invalid_argument("Task traversal needs a visitor");
  visit_entries_impl(
      root, target, policy,
      [&](const TaskFileEntry &entry) {
        return visitor(entry.path, entry.kind == TaskFileKind::Directory,
                       entry.size, entry.depth);
      },
      false);
}
void TaskFile::visit_entries(const std::filesystem::path &root,
                             const std::filesystem::path &target,
                             const TaskFilePolicy &policy,
                             const EntryVisitor &visitor) {
  visit_entries_impl(root, target, policy, visitor, true);
}
namespace {
void visit_entries_impl(const std::filesystem::path &root,
                        const std::filesystem::path &target,
                        const TaskFilePolicy &policy,
                        const TaskFile::EntryVisitor &visitor, bool detailed) {
  if (!visitor)
    throw std::invalid_argument("Task traversal needs an entry visitor");
#if !defined(_WIN32)
  validate_paths(root, target);
  const auto admitted = std::filesystem::weakly_canonical(root);
  auto selected = target.is_absolute() ? target.lexically_normal()
                                       : (admitted / target).lexically_normal();
  if (selected.has_relative_path() && !selected.has_filename())
    selected = selected.parent_path();
  TaskFileDescriptor start;
  protect_path(selected, policy);
  if (selected == admitted)
    start = TaskFileDescriptor(::open(
        admitted.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  else {
    const auto parent = parent_directory(root, selected, policy, false);
    start = TaskFileDescriptor(
        ::openat(parent.directory.value, parent.name.c_str(),
                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  }
  if (start.value < 0)
    throw std::runtime_error(
        "The task folder is unavailable or is a symbolic link");
  if (selected == admitted)
    check_root_identity(start.value, policy);
  const auto walk = [&](auto &&self, TaskFileDescriptor directory,
                        const std::filesystem::path &path,
                        std::size_t depth) -> void {
    struct stat current{};
    if (::fstat(directory.value, &current) != 0)
      throw std::runtime_error("The task folder could not be checked");
    protect_identity(current, policy);
    const auto handle = ::fdopendir(directory.value);
    if (!handle)
      throw std::runtime_error("The task folder could not be read");
    directory.value = -1;
    std::unique_ptr<DIR, DirectoryCloser> entries(handle);
    for (;;) {
      if ((policy.cancellation.stop_requested() ||
           (policy.cancellation_probe && policy.cancellation_probe())))
        throw std::runtime_error("The file action was stopped");
      errno = 0;
      const auto entry = ::readdir(entries.get());
      if (!entry) {
        if (errno)
          throw std::runtime_error("The task folder could not be read");
        break;
      }
      if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, ".."))
        continue;
      struct stat metadata{};
      const auto child = path / entry->d_name;
      if (::fstatat(::dirfd(entries.get()), entry->d_name, &metadata,
                    AT_SYMLINK_NOFOLLOW) != 0)
        continue;
      if (!detailed && !S_ISDIR(metadata.st_mode) && !S_ISREG(metadata.st_mode))
        continue;
      try {
        protect_path(child, policy);
        protect_identity(metadata, policy);
      } catch (const std::runtime_error &) {
        continue;
      }
      const bool is_directory = S_ISDIR(metadata.st_mode);
      TaskFileEntry item{
          child,
          is_directory                ? TaskFileKind::Directory
          : S_ISREG(metadata.st_mode) ? TaskFileKind::Regular
          : S_ISLNK(metadata.st_mode) ? TaskFileKind::SymbolicLink
                                      : TaskFileKind::Special,
          metadata.st_size < 0 ? 0
                               : static_cast<std::uintmax_t>(metadata.st_size),
          static_cast<unsigned>(metadata.st_mode & 0777),
          {},
          depth};
      if (item.kind == TaskFileKind::SymbolicLink) {
        std::vector<char> bytes(4096);
        for (;;) {
          const auto count = ::readlinkat(::dirfd(entries.get()), entry->d_name,
                                          bytes.data(), bytes.size());
          if (count < 0)
            throw std::runtime_error("A task link changed during traversal");
          if (static_cast<std::size_t>(count) < bytes.size()) {
            item.link_target = std::string(bytes.data(), count);
            break;
          }
          if (bytes.size() >= 65536)
            throw std::runtime_error("The task link exceeds the path policy");
          bytes.resize(bytes.size() * 2);
        }
        struct stat after{};
        if (::fstatat(::dirfd(entries.get()), entry->d_name, &after,
                      AT_SYMLINK_NOFOLLOW) != 0 ||
            after.st_dev != metadata.st_dev ||
            after.st_ino != metadata.st_ino || !S_ISLNK(after.st_mode))
          throw std::runtime_error("A task link changed during traversal");
      }
      if (visitor(item) && is_directory) {
        TaskFileDescriptor next(
            ::openat(::dirfd(entries.get()), entry->d_name,
                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        // A disappearing or replaced directory does not authorize its
        // replacement.
        struct stat pinned{};
        if (next.value < 0 || ::fstat(next.value, &pinned) != 0 ||
            pinned.st_dev != metadata.st_dev ||
            pinned.st_ino != metadata.st_ino)
          continue;
        self(self, std::move(next), child, depth + 1);
      }
    }
  };
  walk(walk, std::move(start), selected, 0);
#else
  (void)root;
  (void)target;
  (void)policy;
  (void)visitor;
  (void)detailed;
  throw std::runtime_error(
      "Native task file access is unavailable on this platform");
#endif
}
} // namespace
void TaskFile::create_directory(const std::filesystem::path &root,
                                const std::filesystem::path &target,
                                const TaskFilePolicy &policy) {
#if !defined(_WIN32)
  const auto parent = parent_directory(root, target, policy, true);
  struct stat current{};
  if (::fstatat(parent.directory.value, parent.name.c_str(), &current,
                AT_SYMLINK_NOFOLLOW) == 0) {
    if (!S_ISDIR(current.st_mode))
      throw std::runtime_error("The requested folder name is already in use");
    protect_identity(current, policy);
    return;
  }
  if (errno != ENOENT ||
      (policy.cancellation.stop_requested() ||
       (policy.cancellation_probe && policy.cancellation_probe())))
    throw std::runtime_error("The folder action cannot proceed");
  if (policy.before_effect)
    policy.before_effect();
  if (::mkdirat(parent.directory.value, parent.name.c_str(), 0700) != 0 ||
      ::fsync(parent.directory.value) != 0)
    throw std::runtime_error("The folder could not be committed");
#else
  (void)root;
  (void)target;
  (void)policy;
  throw std::runtime_error(
      "Native folder creation is unavailable on this platform");
#endif
}
void TaskFile::rename(const std::filesystem::path &root,
                      const std::filesystem::path &target,
                      const std::filesystem::path &destination,
                      const TaskFilePolicy &policy) {
#if defined(__APPLE__) || defined(__linux__)
  const auto from = parent_directory(root, target, policy, false);
  const auto to = parent_directory(root, destination, policy, false);
  struct stat current{};
  if (::fstatat(from.directory.value, from.name.c_str(), &current,
                AT_SYMLINK_NOFOLLOW) != 0)
    throw std::runtime_error("The source entry is unavailable");
  if (S_ISDIR(current.st_mode)) {
    protect_identity(current, policy);
    protect_directory(root, target, policy);
  } else if (S_ISLNK(current.st_mode))
    protect_identity(current, policy); // Move the entry, never its target.
  else
    protect_inode(current, policy);
  if ((policy.cancellation.stop_requested() ||
       (policy.cancellation_probe && policy.cancellation_probe())))
    throw std::runtime_error("The file action was stopped");
  if (policy.before_effect)
    policy.before_effect();
#if defined(__APPLE__)
  const auto result =
      ::renameatx_np(from.directory.value, from.name.c_str(),
                     to.directory.value, to.name.c_str(), RENAME_EXCL);
#else
  const auto result =
      ::syscall(SYS_renameat2, from.directory.value, from.name.c_str(),
                to.directory.value, to.name.c_str(), 1U /* RENAME_NOREPLACE */);
#endif
  if (result != 0)
    throw std::runtime_error(
        "The entry could not be renamed without replacement");
  if (::fsync(from.directory.value) != 0 || ::fsync(to.directory.value) != 0)
    throw std::runtime_error("The entry rename could not be committed");
#else
  (void)root;
  (void)target;
  (void)destination;
  (void)policy;
  throw std::runtime_error(
      "Native exclusive rename is unavailable on this platform");
#endif
}
void TaskFile::remove(const std::filesystem::path &root,
                      const std::filesystem::path &target,
                      const TaskFilePolicy &policy) {
#if !defined(_WIN32)
  const auto parent = parent_directory(root, target, policy, false);
  struct stat current{};
  if (::fstatat(parent.directory.value, parent.name.c_str(), &current,
                AT_SYMLINK_NOFOLLOW) != 0)
    throw std::runtime_error("The entry to remove is unavailable");
  const bool directory = S_ISDIR(current.st_mode);
  if (directory)
    protect_directory(root, target, policy);
  if (directory || S_ISLNK(current.st_mode))
    protect_identity(current,
                     policy); // Unlinking a link never follows its target.
  else
    protect_inode(current, policy);
  if ((policy.cancellation.stop_requested() ||
       (policy.cancellation_probe && policy.cancellation_probe())))
    throw std::runtime_error("The file action was stopped");
  if (policy.before_effect)
    policy.before_effect();
  if (::unlinkat(parent.directory.value, parent.name.c_str(),
                 directory ? AT_REMOVEDIR : 0) != 0)
    throw std::runtime_error("The task file could not be removed");
  if (::fsync(parent.directory.value) != 0)
    throw std::runtime_error("The task file removal could not be committed");
#else
  (void)root;
  (void)target;
  (void)policy;
  throw std::runtime_error(
      "Native task file writes are unavailable on this platform");
#endif
}
} // namespace naim::execution
