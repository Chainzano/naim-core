#include "naim/install/install/node_install_service.h"

#include <filesystem>

#include "naim/install/install/install_options_error.h"

namespace naim::launcher {

InstallResult NodeInstallService::Install(const NodeInstallOptions& options) const {
  CheckRoles(options);
  CheckInstalledRoles(options);
  if (options.control) {
    ControllerInstallOptions all{.target = options.target,
                                 .control = *options.control,
                                 .agent = options.agent,
                                 .connector = options.connector};
    all.node_name = options.node_name.value_or(all.node_name);
    return installation_.InstallController(all);
  }
  if (options.agent) {
    HostdInstallOptions agent{
        .target = options.target, .agent = *options.agent, .connection = *options.connection};
    agent.node_name = options.node_name.value_or(agent.node_name);
    return installation_.InstallHostd(agent);
  }
  return installation_.InstallConnector({.target = options.target,
                                         .node_name = options.node_name.value_or(""),
                                         .connector = *options.connector});
}

std::set<std::string> NodeInstallService::ServicesOf(const std::vector<std::string>& roles) {
  std::set<std::string> services;
  for (const auto& role : roles) {
    if (role == "control") {
      services.insert("controller");
    } else if (role == "compute" || role == "storage") {
      services.insert("hostd");
    } else if (role == "connector") {
      services.insert(role);
    } else {
      throw InstallOptionsError("A node has no role " + role + ".");
    }
  }
  return services;
}

void NodeInstallService::CheckRoles(const NodeInstallOptions& options) {
  if (!options.control && !options.agent && !options.connector) {
    throw InstallOptionsError("The node needs one or more roles.");
  }
  if (options.agent && !options.agent->compute && !options.agent->storage) {
    throw InstallOptionsError("The agent needs the role compute or storage.");
  }
  if (options.connector && options.agent && !options.control) {
    throw InstallOptionsError(
        "The role connector needs the role control, or a computer without other roles.");
  }
  const bool needs_connection = options.agent && !options.control;
  if (needs_connection && (!options.connection || options.connection->controller_url.empty())) {
    throw InstallOptionsError(
        "A node without the role control needs the address of a control node.");
  }
  if (!needs_connection && options.connection) {
    throw InstallOptionsError("Only an agent without the role control needs another control node.");
  }
  if (options.target.layout.config_path.extension() != ".toml") {
    throw InstallOptionsError("The name of the configuration file must end with .toml.");
  }
}

void NodeInstallService::CheckInstalledRoles(const NodeInstallOptions& options) const {
  const auto& config = options.target.layout.config_path;
  if (!std::filesystem::exists(config)) {
    return;
  }
  const auto installed = config_loader_.Load(config);
  const auto check = [&](const bool installed_role, const bool new_role, const std::string& role) {
    if (installed_role && !new_role) {
      throw InstallOptionsError("This computer has the role " + role +
                                ". Give all roles of the computer, or first remove the role from " +
                                config.string() + ".");
    }
  };
  const auto& roles = installed.hostd.roles;
  check(installed.controller.db_path.has_value(), options.control.has_value(), "control");
  check(installed.hostd.node_name.has_value(), options.agent.has_value(), "compute or storage");
  check(roles.contains("compute"), options.agent && options.agent->compute, "compute");
  check(roles.contains("storage"), options.agent && options.agent->storage, "storage");
  check(installed.connector.listen_port.has_value(), options.connector.has_value(), "connector");
}

}  // namespace naim::launcher
