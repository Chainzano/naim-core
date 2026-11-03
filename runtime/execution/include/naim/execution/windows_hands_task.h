#pragma once
#if defined(_WIN32)

#include "naim/execution/json.h"
#include "naim/execution/windows_sandbox.h"
#include "naim/execution/workspace_files.h"

namespace naim::execution {
struct WindowsHandsTaskConfig {
  WindowsSandboxScope scope;
  std::filesystem::path private_state;
  std::string principal, grant_id, source_id;
  ProcessSessionLimits process_limits;
  WorkspaceFileLimits file_limits;
};

// One task owner inside Hands. Head supplies current authorization for every
// call. The callback checks the real retained grant, not model text. No process
// request can replace this callback, the principal, mounts or private state.
class WindowsHandsTask final {
public:
  using Authority = std::function<void(bool changing)>;
  WindowsHandsTask(WindowsHandsTaskConfig config, Authority authority);
  ~WindowsHandsTask();
  WindowsHandsTask(const WindowsHandsTask &) = delete;
  WindowsHandsTask &operator=(const WindowsHandsTask &) = delete;
  Json Call(const std::string &operation, const Json &request);
  // Service shutdown stops this lifetime's admission and processes. It does
  // not cancel the retained user grant or replay work after service restart.
  Json Shutdown();
  std::string BindingId() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution

#endif
