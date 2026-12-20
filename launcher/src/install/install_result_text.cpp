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
  if (result.security) {
    text += Of(*result.security);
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

std::string InstallResultText::Of(const NodeSecurityState security) {
  const std::string command = "next_step_security=sudo naim-cli node security\n";
  switch (security) {
    case NodeSecurityState::kLoaded:
      return "node_security=files written, AppArmor profiles loaded\n";
    case NodeSecurityState::kAppArmorOff:
      return "node_security=files written, AppArmor is off\n";
    case NodeSecurityState::kNotLoaded:
      return "node_security=files written, AppArmor profiles NOT loaded\n" + command;
    case NodeSecurityState::kNoFiles:
      return "node_security=NOT installed, a user service cannot write the files\n" + command;
  }
  return "";
}

std::string InstallResultText::Name(const NodeSecurityState security) {
  switch (security) {
    case NodeSecurityState::kLoaded:
      return "loaded";
    case NodeSecurityState::kAppArmorOff:
      return "apparmor_off";
    case NodeSecurityState::kNotLoaded:
      return "not_loaded";
    case NodeSecurityState::kNoFiles:
      return "no_files";
  }
  return "";
}

std::string InstallResultText::RegistrationCommand(const InstallResult& result,
                                                   const InstalledProgram) {
  if (result.agent_public_key.empty() || result.controller_url.empty()) {
    return "";
  }
  return "naim-cli node connect --db <controller-db> " + result.node_name +
         " --public-key " + result.agent_public_key.string();
}

}  // namespace naim::launcher
