#pragma once

#include "naim/execution/process_sessions.h"

namespace naim::execution {

// Supplied by Hands, never deserialized from a process request. Runtime mounts
// contain public tools and libraries, not credentials or service sockets.
struct LinuxRuntimeMount {
  std::filesystem::path source, destination;
};
struct LinuxSandboxScope {
  std::string task_id;
  std::filesystem::path launcher;
  // A private task copy, not a live user folder. Populate it with independent
  // file copies before admission. Its parent remains outside every sandbox.
  std::filesystem::path workspace;
  std::vector<LinuxRuntimeMount> runtime;
  std::map<std::string, std::string> environment;
  ProcessResourceAccess access = ProcessResourceAccess::Change;
  std::chrono::milliseconds runtime_limit{0};
};

// Linux bubblewrap admission for the native ProcessSession adapter. This scope
// has no network grant. Public network work uses a separate authorized broker.
// Scope construction checks the initial task copy. Hands must exclude other
// host writers and keep the launcher/runtime paths under trusted control.
class LinuxSandbox final {
public:
  explicit LinuxSandbox(LinuxSandboxScope scope);
  ProcessLaunch Admit(const ProcessStartRequest &request) const;
  const std::filesystem::path &Workspace() const noexcept;
  const std::string &LauncherVersion() const noexcept;

private:
  LinuxSandboxScope scope_;
  std::filesystem::path cgroup_;
  std::string launcher_stamp_, launcher_version_;
};
} // namespace naim::execution
