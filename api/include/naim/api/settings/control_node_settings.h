#pragma once

#include <string>

#include "naim/control/settings/control_settings.h"
#include "naim/http/sign_in_settings.h"

namespace naim::controller {

// Who can call the MCP endpoint, besides the local computer and the public
// address. The lists have commas.
struct McpSettings {
  std::string allowed_hosts;
  std::string allowed_origins;
  std::string skill_archive = "/runtime/mcp/naim-mcp.zip";
};

// The service of the managed operations. Without both values it is off.
struct ManagedOperationsSettings {
  std::string url;
  std::string token_file;
};

// The settings of a control node. A program fills them, or reads them from its
// environment with ControlNodeSettingsLoader. The node itself reads no variables.
struct ControlNodeSettings {
  ControlSettings control;
  SignInSettings sign_in;
  McpSettings mcp;
  ManagedOperationsSettings managed_operations;
};

}  // namespace naim::controller
