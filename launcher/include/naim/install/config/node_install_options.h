#pragma once

#include <optional>
#include <string>

#include "naim/install/config/install_options.h"

namespace naim::launcher {

// All roles of one computer. A role without options is not on the computer.
struct NodeInstallOptions {
  InstallTarget target;
  std::optional<std::string> node_name;
  std::optional<ControlRoleOptions> control;
  std::optional<AgentRoleOptions> agent;
  // Only for an agent without the role control on the same computer.
  std::optional<ControlNodeConnection> connection;
  std::optional<ConnectorRoleOptions> connector;
};

}  // namespace naim::launcher
