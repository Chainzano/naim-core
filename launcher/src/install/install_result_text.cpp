#include "naim/install/install/install_result_text.h"

namespace naim::launcher {

std::string InstallResultText::Of(const InstallResult& result, const InstalledProgram program) {
  std::string text;
  if (!result.controller_internal_url.empty()) {
    text = "installed controller\ncontroller_api_url=" + result.controller_url +
           "\ncontroller_internal_url=" + result.controller_internal_url + "\n";
  } else if (!result.agent_public_key.empty()) {
    text = "installed hostd\nnode=" + result.node_name + "\n";
    if (const auto command = RegistrationCommand(result, program); !command.empty()) {
      text += "controller_url=" + result.controller_url + "\nnext_step_register=" + command + "\n";
    }
  } else {
    text = "installed server connector \nnode=" + result.node_name + "\n";
  }
  return text + "next_step=" + result.status_command + "\n";
}

std::string InstallResultText::Of(const std::vector<ServiceState>& services) {
  std::string text;
  for (const auto& service : services) {
    text += service.unit + " installed=" + (service.installed ? "yes" : "no") + "\n";
  }
  return text;
}

std::string InstallResultText::RegistrationCommand(const InstallResult& result,
                                                   const InstalledProgram program) {
  if (result.agent_public_key.empty() || result.controller_url.empty()) {
    return "";
  }
  return (program == InstalledProgram::kNaimCli
              ? "naim-cli node connect --db <controller-db> "
              : "naim-node connect-hostd --db <controller-db> --node ") +
         result.node_name + " --public-key " + result.agent_public_key.string();
}

}  // namespace naim::launcher
