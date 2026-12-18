#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace naim::launcher {

class LauncherRuntimeLock final {
public:
  LauncherRuntimeLock() = default;
  LauncherRuntimeLock(const LauncherRuntimeLock &) = delete;
  LauncherRuntimeLock &operator=(const LauncherRuntimeLock &) = delete;
  LauncherRuntimeLock(LauncherRuntimeLock &&other) noexcept;
  LauncherRuntimeLock &operator=(LauncherRuntimeLock &&other) noexcept;
  ~LauncherRuntimeLock();

  static std::optional<LauncherRuntimeLock>
  TryAcquire(const std::filesystem::path &lock_path);

  [[nodiscard]] bool acquired() const { return handle_ != kInvalidHandle; }

private:
  static constexpr std::intptr_t kInvalidHandle = -1;

  explicit LauncherRuntimeLock(std::intptr_t handle);
  void Release();

  std::intptr_t handle_ = kInvalidHandle;
};

} // namespace naim::launcher
