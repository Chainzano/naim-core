#include "naim/host/app/hostd_file_support.h"

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "naim/platform/posix_file_descriptor.h"
#include "naim/security/crypto_utils.h"

namespace naim::hostd {

void HostdFileSupport::WriteTextFile(
    const std::string& path,
    const std::string& contents) const {
  const std::filesystem::path file_path(path);
  if (file_path.has_parent_path()) {
    std::filesystem::create_directories(file_path.parent_path());
  }

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    throw std::runtime_error("failed to open file for write: " + path);
  }
  out << contents;
  if (!out.good()) {
    throw std::runtime_error("failed to write file: " + path);
  }
}

void HostdFileSupport::WriteStateSnapshot(
    const std::string& path, const std::string& contents) const {
#if !defined(_WIN32)
  using platform::PosixFileDescriptor;
  const std::filesystem::path target(path);
  const auto name = target.filename();
  if (!target.is_absolute() || name.empty() || name == "." || name == ".." ||
      std::find(target.begin(), target.end(), "..") != target.end() ||
      path.find(char{0}) != std::string::npos) {
    throw std::runtime_error("Invalid state snapshot path.");
  }

  // The application can change entries on the shared disk. Keep each parent
  // open while resolving the next component, including newly made directories.
  constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  PosixFileDescriptor parent(::open("/", flags));
  if (parent.Get() < 0) throw std::runtime_error("Cannot open the snapshot root.");
  for (const auto& part : target.parent_path().relative_path()) {
    if (part == ".") continue;
    int fd = ::openat(parent.Get(), part.c_str(), flags);
    if (fd < 0 && errno == ENOENT) {
      if (::mkdirat(parent.Get(), part.c_str(), 0755) != 0 && errno != EEXIST) {
        throw std::runtime_error("Cannot create the snapshot directory.");
      }
      fd = ::openat(parent.Get(), part.c_str(), flags);
    }
    if (fd < 0) throw std::runtime_error("Cannot open the snapshot directory without links.");
    PosixFileDescriptor child(fd);
    parent.Swap(child);
  }

  const int dir = parent.Get();
  struct stat previous{};
  mode_t mode = 0644;
  if (::fstatat(dir, name.c_str(), &previous, AT_SYMLINK_NOFOLLOW) == 0) {
    if (!S_ISREG(previous.st_mode) || previous.st_nlink != 1) {
      throw std::runtime_error("Expected a regular snapshot file without links.");
    }
    mode &= previous.st_mode;
  } else if (errno != ENOENT) {
    throw std::runtime_error("Cannot check the state snapshot.");
  }

  const auto temporary = ".snapshot-" + naim::ComputeSha256Hex(naim::RandomTokenBase64(16));
  PosixFileDescriptor file(::openat(dir, temporary.c_str(),
      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode));
  if (file.Get() < 0) throw std::runtime_error("Cannot create the temporary snapshot.");
  try {
    std::size_t offset = 0;
    while (offset < contents.size()) {
      const auto count = ::write(file.Get(), contents.data() + offset, contents.size() - offset);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) throw std::runtime_error("Cannot write the state snapshot.");
      offset += static_cast<std::size_t>(count);
    }
    if (::fsync(file.Get()) != 0 || ::renameat(dir, temporary.c_str(), dir, name.c_str()) != 0) {
      throw std::runtime_error("Cannot publish the state snapshot.");
    }
  } catch (...) {
    ::unlinkat(dir, temporary.c_str(), 0);
    throw;
  }
  if (::fsync(dir) != 0) throw std::runtime_error("Cannot sync the snapshot directory.");
#else
  static_cast<void>(path);
  static_cast<void>(contents);
  throw std::runtime_error("Shared state snapshots require POSIX file operations.");
#endif
}

void HostdFileSupport::RemoveFileIfExists(const std::string& path) const {
  std::error_code error;
  std::filesystem::remove(path, error);
  if (error) {
    throw std::runtime_error("failed to remove file '" + path + "': " + error.message());
  }
}

void HostdFileSupport::EnsureParentDirectory(const std::string& path) const {
  const std::filesystem::path file_path(path);
  if (file_path.has_parent_path()) {
    std::filesystem::create_directories(file_path.parent_path());
  }
}

}  // namespace naim::hostd
