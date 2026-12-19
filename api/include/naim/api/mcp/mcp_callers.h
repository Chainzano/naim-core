#pragma once

#include <optional>
#include <set>
#include <string>

namespace naim::controller {

// The host names and the web origins that can call the MCP endpoint. A web
// page can send requests to each address that a browser reaches, so a wrong
// name or origin gets no answer.
class McpCallers final {
 public:
  // The host and the origin of NAIM_WEBAUTHN_ORIGIN, the names of the local
  // computer, and the lists of NAIM_MCP_ALLOWED_HOSTS and
  // NAIM_MCP_ALLOWED_ORIGINS (with commas).
  static McpCallers FromEnvironment();

  // The name in a Host header, without the port. nullopt: not a Host header.
  static std::optional<std::string> HostName(const std::string& header);
  bool AllowsHost(const std::string& name) const { return hosts_.contains(name); }
  bool AllowsOrigin(const std::string& origin) const { return origins_.contains(origin); }

 private:
  static std::set<std::string> List(const char* variable);

  std::set<std::string> hosts_{"localhost", "127.0.0.1", "[::1]"};
  std::set<std::string> origins_;
};

}  // namespace naim::controller
