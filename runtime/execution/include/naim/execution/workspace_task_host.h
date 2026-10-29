#pragma once
#include "naim/execution/process_session.h"
#include "naim/execution/task_copy.h"
#include <memory>

namespace naim::execution {
struct WorkspaceTaskHostConfig {
  std::filesystem::path private_state, runtime_root, bindings_directory;
  std::filesystem::path service_executable, sandbox_launcher;
  std::string principal;
  std::vector<std::filesystem::path> public_runtime;
  TaskCopyLimits copy_limits;
  std::size_t active_tasks = 8;
};

// A trusted Head service. The caller must check the current user's source
// resource grant before Create. No model argument can select these settings,
// issue a grant, or choose an endpoint, executable, environment or state path.
class WorkspaceTaskHost final {
public:
  explicit WorkspaceTaskHost(WorkspaceTaskHostConfig config);
  ~WorkspaceTaskHost();
  WorkspaceTaskHost(const WorkspaceTaskHost &) = delete;
  WorkspaceTaskHost &operator=(const WorkspaceTaskHost &) = delete;
  Json Prepare(const std::filesystem::path &source,
               ProcessResourceAccess access);
  Json Create(const std::filesystem::path &source,
              const std::string &expected_source_id,
              const std::string &operation_id, ProcessResourceAccess access,
              TaskFilePolicy source_policy);
  Json State(const std::string &operation_id);
  Json Cancel(const std::string &operation_id);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution
