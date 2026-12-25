#include "naim/host/state_apply/hostd_assignment_lock.h"

#include <filesystem>
#include <utility>

namespace naim::hostd {

HostdAssignmentLock::HostdAssignmentLock(NodeLock lock)
    : lock_(std::move(lock)) {}

std::optional<HostdAssignmentLock> HostdAssignmentLock::TryAcquire(
    const std::string& state_root,
    const std::string& node_name) {
  const auto lock_path =
      std::filesystem::path(state_root) / node_name / "assignment.lock";
  auto lock = NodeLock::TryAcquire(lock_path);
  if (!lock) {
    return std::nullopt;
  }
  return HostdAssignmentLock(std::move(*lock));
}

}  // namespace naim::hostd
