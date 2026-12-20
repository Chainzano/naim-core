#pragma once

#include <string>
#include <vector>

#include "naim/install/config/install_result.h"
#include "naim/install/config/installed_program.h"
#include "naim/install/config/node_security_state.h"
#include "naim/install/config/service_state.h"

namespace naim::launcher {

// Results of LauncherInstallService as lines for a terminal. The programs of a
// node write the same lines.
class InstallResultText final {
 public:
  static std::string Of(const InstallResult& result, InstalledProgram program);
  static std::string Of(const std::vector<ServiceState>& services);
  // It tells what is missing and names the command that adds it.
  static std::string Of(NodeSecurityState security);
  // The name of the state in a JSON answer: loaded, apparmor_off, not_loaded or no_files.
  static std::string Name(NodeSecurityState security);
  // The command for the computer of the control node, so that it accepts the
  // agent. Empty if this is not necessary.
  static std::string RegistrationCommand(const InstallResult& result, InstalledProgram program);
};

}  // namespace naim::launcher
