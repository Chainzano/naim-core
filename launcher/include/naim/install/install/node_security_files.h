#pragma once

#include <filesystem>
#include <string>

#include "naim/install/config/install_layout.h"
#include "naim/install/platform/process_runner.h"

namespace naim::launcher {

// Places the files that the agent and its containers need for their isolation: two
// programs, the seccomp profile and the AppArmor profiles.
class NodeSecurityFiles final {
 public:
  explicit NodeSecurityFiles(const ProcessRunner& process_runner);

  // Each installation replaces the files. `load_profiles`: if the kernel has AppArmor,
  // it loads the profiles. The paths are fixed, so a layout without the systemd folder
  // of a system (a user service, a folder for a check) gets no files.
  void Install(const InstallLayout& layout, bool load_profiles) const;

 private:
  static std::filesystem::path AppArmorParser(const std::filesystem::path& root);
  static void MakeFolder(const std::filesystem::path& folder);
  // An agent that runs can read the file, so it changes in one step.
  static void Write(const std::filesystem::path& path, const std::string& content,
                    std::filesystem::perms mode);

  const ProcessRunner& process_runner_;
};

}  // namespace naim::launcher
