#pragma once

#include <filesystem>

#include "naim/install/config/install_layout.h"
#include "naim/install/config/install_options.h"
#include "naim/launcher/launcher_command_line.h"

namespace naim::launcher {

// Reads the options of the commands "install" and "service".
class LauncherInstallOptionsReader final {
 public:
  explicit LauncherInstallOptionsReader(const InstallLayoutResolver& install_layout_resolver)
      : install_layout_resolver_(install_layout_resolver) {}

  InstallLayout Layout(const LauncherCommandLine& command_line) const;
  ControllerInstallOptions Controller(const std::filesystem::path& self_path,
                                      const LauncherCommandLine& command_line) const;
  HostdInstallOptions Hostd(const std::filesystem::path& self_path,
                            const LauncherCommandLine& command_line) const;
  ConnectorInstallOptions Connector(const std::filesystem::path& self_path,
                                    const LauncherCommandLine& command_line) const;
  ServiceOptions Service(const LauncherCommandLine& command_line) const;

 private:
  InstallTarget Target(const std::filesystem::path& self_path,
                       const LauncherCommandLine& command_line) const;
  static AgentRoleOptions Agent(const LauncherCommandLine& command_line);

  const InstallLayoutResolver& install_layout_resolver_;
};

}  // namespace naim::launcher
