#pragma once
#include "naim/execution/local_hands.h"
#include "naim/execution/workspace_task_host.h"

namespace naim::execution {
struct WorkspaceSourceMapping {
  std::filesystem::path head_root, owner_root;
};
struct WorkspaceOwnerConfig {
  WorkspaceTaskHostConfig tasks;
  std::filesystem::path endpoint;
  std::uint64_t head_uid = 0;
#if defined(_WIN32)
  std::string head_sid;
#endif
  std::vector<WorkspaceSourceMapping> sources;
  TaskFilePolicy source_policy;
  std::size_t source_owners = 128;
  TaskCopyLimits source_import_limits;
  std::size_t retained_source_imports = 128;
};

// Private host service for a containerized Head. Kernel peer identity admits
// one trusted Head; Head remains responsible for current product-user grants.
// Only configured source mappings are accessible. Task processes cannot reach
// this endpoint, routing state or the original source.
class WorkspaceOwnerServer final {
public:
  explicit WorkspaceOwnerServer(WorkspaceOwnerConfig config);
  ~WorkspaceOwnerServer();
  WorkspaceOwnerServer(const WorkspaceOwnerServer &) = delete;
  WorkspaceOwnerServer &operator=(const WorkspaceOwnerServer &) = delete;
  // True when no call runs, the last call ended more than the grace period
  // ago and, on Windows, no Head process that called this owner still runs.
  bool Idle(std::chrono::milliseconds grace) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class WorkspaceOwnerClient final {
public:
  WorkspaceOwnerClient(std::filesystem::path endpoint, std::uint64_t owner_uid);
#if defined(_WIN32)
  WorkspaceOwnerClient(std::filesystem::path endpoint, std::string owner_sid);
#endif
  Json Call(const std::string &principal, const std::filesystem::path &source,
            const std::string &operation, const Json &argument,
            const std::string &binding, bool approved,
            std::chrono::milliseconds timeout, std::stop_token stop = {}) const;

private:
  LocalHandsClient client_;
};
} // namespace naim::execution
