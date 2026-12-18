#include "naim/install/run/launcher_runtime_lock.h"

#include <filesystem>
#include <stdexcept>
#include <system_error>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace naim::launcher {

LauncherRuntimeLock::LauncherRuntimeLock(const std::intptr_t handle)
    : handle_(handle) {}

LauncherRuntimeLock::LauncherRuntimeLock(LauncherRuntimeLock &&other) noexcept
    : handle_(other.handle_) {
  other.handle_ = kInvalidHandle;
}

LauncherRuntimeLock &
LauncherRuntimeLock::operator=(LauncherRuntimeLock &&other) noexcept {
  if (this == &other) {
    return *this;
  }
  Release();
  handle_ = other.handle_;
  other.handle_ = kInvalidHandle;
  return *this;
}

LauncherRuntimeLock::~LauncherRuntimeLock() { Release(); }

void LauncherRuntimeLock::Release() {
  if (handle_ == kInvalidHandle) {
    return;
  }
#if defined(_WIN32)
  CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
  ::close(static_cast<int>(handle_));
#endif
  handle_ = kInvalidHandle;
}

std::optional<LauncherRuntimeLock>
LauncherRuntimeLock::TryAcquire(const std::filesystem::path &lock_path) {
  std::filesystem::create_directories(lock_path.parent_path());
#if defined(_WIN32)
  const HANDLE handle =
      CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION) {
      return std::nullopt;
    }
    throw std::system_error(static_cast<int>(error), std::system_category(),
                            "failed to acquire runtime lock '" +
                                lock_path.string() + "'");
  }
  return LauncherRuntimeLock(reinterpret_cast<std::intptr_t>(handle));
#else
  const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(),
                            "failed to open runtime lock '" +
                                lock_path.string() + "'");
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int lock_error = errno;
    ::close(fd);
    if (lock_error == EWOULDBLOCK || lock_error == EAGAIN) {
      return std::nullopt;
    }
    throw std::system_error(lock_error, std::generic_category(),
                            "failed to acquire runtime lock '" +
                                lock_path.string() + "'");
  }
  return LauncherRuntimeLock(fd);
#endif
}

} // namespace naim::launcher
