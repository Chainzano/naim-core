#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "naim/install/config/node_security_state.h"

namespace naim::launcher {

// What an installation made. An empty value: the installation has no such
// value.
struct InstallResult {
  // The systemd unit of the installed program.
  std::string service;
  // The command that shows the status of the service.
  std::string status_command;
  std::string node_name;
  std::string controller_url;
  // The address of the control node for the containers.
  std::string controller_internal_url;
  // The public key that the control node must accept.
  std::filesystem::path agent_public_key;
  // Only for an installation with the agent.
  std::optional<NodeSecurityState> security;
};

}  // namespace naim::launcher
