#pragma once
#include "naim/execution/workspace_task_host.h"

namespace naim::execution {
// Trusted Head adapter. The authenticated caller supplies the source and
// principal. Tool arguments cannot select routing state or executables.
class WorkspaceTaskRouter final {
public:
  WorkspaceTaskRouter(WorkspaceTaskHostConfig config,
                      std::filesystem::path source, TaskFilePolicy policy = {});
  Json Call(const std::string &operation, const Json &argument,
            const std::string &binding, bool approved,
            std::chrono::milliseconds timeout, std::stop_token stop = {});

private:
  WorkspaceTaskHostConfig config_;
  std::filesystem::path source_;
  TaskFilePolicy policy_;
  WorkspaceTaskHost host_;
};
} // namespace naim::execution
