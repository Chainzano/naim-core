#include "naim/api/mcp/mcp_callers.h"

#include <algorithm>
#include <cctype>
#include <regex>
#include <sstream>

namespace naim::controller {

McpCallers::McpCallers(const McpSettings& settings, const std::string& public_origin)
    : origins_(List(settings.allowed_origins)) {
  auto hosts = List(settings.allowed_hosts);
  for (const auto& origin : List(public_origin)) {
    origins_.insert(origin);
    if (const auto scheme = origin.find("://"); scheme != std::string::npos) {
      hosts.insert(origin.substr(scheme + 3));
    }
  }
  for (const auto& host : hosts) {
    if (const auto name = HostName(host)) {
      hosts_.insert(*name);
    }
  }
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

std::set<std::string> McpCallers::List(const std::string& list) {
  std::set<std::string> entries;
  std::istringstream text(list);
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
