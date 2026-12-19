#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace naim::hostd {

class NodeLock final {
public:
  NodeLock() = default;
  NodeLock(const NodeLock &) = delete;
  NodeLock &operator=(const NodeLock &) = delete;
  NodeLock(NodeLock &&other) noexcept;
  NodeLock &operator=(NodeLock &&other) noexcept;
  ~NodeLock();

  static std::optional<NodeLock>
  TryAcquire(const std::filesystem::path &lock_path);

  [[nodiscard]] bool acquired() const { return handle_ != kInvalidHandle; }

private:
  static constexpr std::intptr_t kInvalidHandle = -1;

  explicit NodeLock(std::intptr_t handle);
  void Release();

  std::intptr_t handle_ = kInvalidHandle;
};

} // namespace naim::hostd
