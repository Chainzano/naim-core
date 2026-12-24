#pragma once

#include <filesystem>

#include "naim/execution/detail/task_file_descriptor.h"

namespace naim::execution::detail {

inline constexpr char kHandsCgroupEnvironment[] = "NAIM_HANDS_CGROUP";

// The operator prepares a dedicated cgroup v2 with finite CPU, memory and
// process limits and permits Hands to move children into it.
TaskFileDescriptor OpenHandsCgroup(const std::filesystem::path &path);

} // namespace naim::execution::detail
