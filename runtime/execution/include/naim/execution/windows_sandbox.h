#pragma once
#if defined(_WIN32)
#include "naim/execution/process_sessions.h"

namespace naim::execution {
struct WindowsRuntimeMount {
  std::filesystem::path source, destination;
};
struct WindowsSandboxScope {
  std::string task_id;
  std::filesystem::path launcher, workspace;
  std::vector<WindowsRuntimeMount> runtime;
  std::map<std::string, std::string> environment;
  ProcessResourceAccess access = ProcessResourceAccess::Change;
  std::chrono::milliseconds runtime_limit{0};
};
// Native AppContainer admission. Each task has a different package SID, an
// independent working copy and no network capability. Head state stays outside
// this scope. Public tools must be in explicitly configured runtime folders.
class WindowsSandbox final {
public:
  explicit WindowsSandbox(WindowsSandboxScope scope);
  ProcessLaunch Admit(const ProcessStartRequest &request) const;
  const std::filesystem::path &Workspace() const noexcept;
  const std::string &LauncherVersion() const noexcept;
  std::string AppContainerSid() const;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};
} // namespace naim::execution
#endif
