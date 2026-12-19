#include "naim/api/mcp/mcp_callers.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <sstream>

namespace naim::controller {

McpCallers McpCallers::FromEnvironment() {
  McpCallers callers;
  auto hosts = List("NAIM_MCP_ALLOWED_HOSTS");
  callers.origins_ = List("NAIM_MCP_ALLOWED_ORIGINS");
  for (const auto& origin : List("NAIM_WEBAUTHN_ORIGIN")) {
    callers.origins_.insert(origin);
    if (const auto scheme = origin.find("://"); scheme != std::string::npos) {
      hosts.insert(origin.substr(scheme + 3));
    }
  }
  for (const auto& host : hosts) {
    if (const auto name = HostName(host)) {
      callers.hosts_.insert(*name);
    }
  }
  return callers;
}

std::optional<std::string> McpCallers::HostName(const std::string& header) {
  static const std::regex kHost(R"((\[[0-9A-Fa-f:.]+\]|[A-Za-z0-9._-]+)(:[0-9]{1,5})?)");
  std::smatch match;
  // std::regex uses the stack for each character.
  if (header.size() > 300 || !std::regex_match(header, match, kHost)) {
    return std::nullopt;
  }
  auto name = match.str(1);
  std::ranges::transform(name, name.begin(), [](const unsigned char letter) {
    return static_cast<char>(std::tolower(letter));
  });
  return name;
}

std::set<std::string> McpCallers::List(const char* variable) {
  std::set<std::string> entries;
  const char* value = std::getenv(variable);
  std::istringstream text(value != nullptr ? value : "");
  for (std::string entry; std::getline(text, entry, ',');) {
    const auto first = entry.find_first_not_of(" \t");
    const auto last = entry.find_last_not_of(" \t/");
    if (first != std::string::npos && last != std::string::npos) {
      entries.insert(entry.substr(first, last - first + 1));
    }
  }
  return entries;
}

}  // namespace naim::controller
