#pragma once

#include <optional>
#include <string>

#include "naim/host/agent/node_lock.h"

namespace naim::hostd {

class HostdAssignmentLock {
 public:
  HostdAssignmentLock() = default;
  HostdAssignmentLock(const HostdAssignmentLock&) = delete;
  HostdAssignmentLock& operator=(const HostdAssignmentLock&) = delete;
  HostdAssignmentLock(HostdAssignmentLock&&) noexcept = default;
  HostdAssignmentLock& operator=(HostdAssignmentLock&&) noexcept = default;

  static std::optional<HostdAssignmentLock> TryAcquire(
      const std::string& state_root,
      const std::string& node_name);

  [[nodiscard]] bool acquired() const { return lock_.acquired(); }

 private:
  explicit HostdAssignmentLock(NodeLock lock);

  NodeLock lock_;
};

}  // namespace naim::hostd
