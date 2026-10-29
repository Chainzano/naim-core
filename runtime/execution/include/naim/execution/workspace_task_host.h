#pragma once
#include "naim/execution/process_session.h"
#include "naim/execution/task_copy.h"
#include <memory>

namespace naim::execution {
struct WorkspaceTaskHostConfig {
  std::filesystem::path private_state, runtime_root, bindings_directory;
  std::filesystem::path service_executable, sandbox_launcher;
  std::filesystem::path git_executable = "/usr/bin/git";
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
  // Closes execution admission and waits for owner stop receipts. Retained
  // files and historical effects remain readable. Only a confirmed stop frees
  // the active execution slot; an unavailable or uncertain owner does not.
  Json Stop(const std::string &operation_id, const std::string &binding_id);
  // Observes captured bytes only. This does not authorize or apply changes to
  // the original source. The binding and current read grant must still match.
  Json Preview(const std::string &operation_id, const std::string &binding_id,
               const std::filesystem::path &path,
               TaskFilePolicy source_policy = {},
               bool compare_original = false);
  // Head must check original-source write authority before ApplyFile(false).
  // Check mode closes/observes an already selected immutable intent.
  Json ApplyFile(const std::string &operation_id, const std::string &binding_id,
                 const std::string &review_id, bool check,
                 TaskFilePolicy source_policy = {});

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution
