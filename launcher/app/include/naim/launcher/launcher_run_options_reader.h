#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "naim/install/config/generated_config_loader.h"
#include "naim/install/config/install_layout.h"
#include "naim/install/config/launcher_options.h"
#include "naim/launcher/launcher_command_line.h"

namespace naim::launcher {

// Reads the options of the command "run". A flag has priority over the
// configuration file of the node, and the file over the default.
class LauncherRunOptionsReader final {
 public:
  LauncherRunOptionsReader(const InstallLayoutResolver& install_layout_resolver,
                           const GeneratedConfigLoader& config_loader)
      : install_layout_resolver_(install_layout_resolver), config_loader_(config_loader) {}

  ControllerRunOptions Controller(const LauncherCommandLine& command_line) const;
  HostdRunOptions Hostd(const LauncherCommandLine& command_line) const;
  ConnectorRunOptions Connector(const LauncherCommandLine& command_line) const;

 private:
  // Without a file all values are empty.
  GeneratedConfig LoadConfig() const;
  RunMode Mode(const LauncherCommandLine& command_line) const;
  static std::filesystem::path PathOf(const LauncherCommandLine& command_line,
                                      const std::string& flag,
                                      const std::optional<std::filesystem::path>& installed,
                                      const std::filesystem::path& fallback);
  // The storage folder in the file of NAIM_NODE_CONFIG_PATH.
  static std::string StorageRootOfNodeConfig();

  const InstallLayoutResolver& install_layout_resolver_;
  const GeneratedConfigLoader& config_loader_;
};

}  // namespace naim::launcher
