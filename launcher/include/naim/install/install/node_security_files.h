#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "naim/install/config/node_security_state.h"

namespace naim::launcher {

// Places the files that the agent and its containers need for their isolation: two
// programs, the seccomp profile and the AppArmor profiles.
class NodeSecurityFiles final {
 public:
  // Runs a program with its arguments and returns the exit code.
  using RunProgram = std::function<int(const std::vector<std::string>&)>;

  NodeSecurityFiles();
  explicit NodeSecurityFiles(RunProgram run_program);

  // `host_root` is the root folder of the computer: "/", or its mount in a container.
  // Each installation replaces the files. If AppArmor is on, `load_profiles` gives the
  // profiles to the kernel with the parser of the computer. Throws if this fails.
  NodeSecurityState Install(const std::filesystem::path& host_root, bool load_profiles) const;

 private:
  static bool AppArmorIsOn(const std::filesystem::path& host_root);
  // The path of the parser below `host_root`.
  static std::string AppArmorParser(const std::filesystem::path& host_root);
  static void MakeFolder(const std::filesystem::path& folder);
  // An agent that runs can read the file, so it changes in one step.
  static void Write(const std::filesystem::path& path, const std::string& content,
                    std::filesystem::perms mode);

  RunProgram run_program_;
};

}  // namespace naim::launcher
