#pragma once

#include <set>
#include <string>
#include <vector>

#include "naim/install/config/generated_config_loader.h"
#include "naim/install/config/install_result.h"
#include "naim/install/config/node_install_options.h"
#include "naim/install/install/launcher_install_service.h"

namespace naim::launcher {

// Installs the roles of a computer together and checks that they agree.
class NodeInstallService final {
 public:
  NodeInstallService(const LauncherInstallService& installation,
                     const GeneratedConfigLoader& config_loader)
      : installation_(installation), config_loader_(config_loader) {}

  // Throws InstallOptionsError if the roles do not agree with each other or with
  // the roles that the computer has.
  InstallResult Install(const NodeInstallOptions& options) const;
  // The services of the roles "control", "compute", "storage" and "connector",
  // in the form of LauncherInstallService. Throws InstallOptionsError for another
  // role.
  static std::set<std::string> ServicesOf(const std::vector<std::string>& roles);

 private:
  static void CheckRoles(const NodeInstallOptions& options);
  // One configuration file has all roles of the computer, and an installation
  // writes it again. Throws if a role of the file would go away.
  void CheckInstalledRoles(const NodeInstallOptions& options) const;

  const LauncherInstallService& installation_;
  const GeneratedConfigLoader& config_loader_;
};

}  // namespace naim::launcher
