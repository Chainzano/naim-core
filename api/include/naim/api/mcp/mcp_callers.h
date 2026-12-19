#pragma once

#include <optional>
#include <set>
#include <string>

#include "naim/api/settings/control_node_settings.h"

namespace naim::controller {

// The host names and the web origins that can call the MCP endpoint. A web
// page can send requests to each address that a browser reaches, so a wrong
// name or origin gets no answer.
class McpCallers final {
 public:
  // The names of the local computer, the host and the origin of the sign-in, and
  // the lists of the settings.
  McpCallers(const McpSettings& settings, const std::string& public_origin);

  // The name in a Host header, without the port. nullopt: not a Host header.
  static std::optional<std::string> HostName(const std::string& header);
  bool AllowsHost(const std::string& name) const { return hosts_.contains(name); }
  bool AllowsOrigin(const std::string& origin) const { return origins_.contains(origin); }

 private:
  static std::set<std::string> List(const std::string& text);

  std::set<std::string> hosts_{"localhost", "127.0.0.1", "[::1]"};
  std::set<std::string> origins_;
};

}  // namespace naim::controller
