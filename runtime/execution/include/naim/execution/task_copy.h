#pragma once
#include "naim/execution/json.h"
#include "naim/execution/task_files.h"

namespace naim::execution {
struct TaskCopyLimits {
  std::uintmax_t file_bytes = 512ULL * 1024 * 1024;
  std::uintmax_t total_bytes = 2ULL * 1024 * 1024 * 1024;
  std::uintmax_t reserve_bytes = 256ULL * 1024 * 1024;
  std::size_t entries = 200000, depth = 256;
  std::size_t manifest_bytes = 64ULL * 1024 * 1024;
};
struct TaskCopyResult {
  Json entries = Json::array();
  std::uintmax_t bytes = 0;
  std::size_t unavailable_entries = 0;
};
// Head supplies the source grant, a new destination in a private parent, and
// the workspace path seen inside Hands. No processes may use the copy until
// this call and the Head source-identity check both finish. Links are copied,
// not expanded. IPC/device entries remain unavailable and are reported in the
// manifest. Hard links never connect the copy to the source.
TaskCopyResult create_task_copy(const std::filesystem::path &source,
                                const std::filesystem::path &destination,
                                const std::filesystem::path &visible_workspace,
                                const TaskFilePolicy &source_policy,
                                TaskCopyLimits limits = {});
} // namespace naim::execution
