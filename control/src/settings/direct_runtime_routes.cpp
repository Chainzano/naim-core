#include "naim/control/settings/direct_runtime_routes.h"

#include <algorithm>
#include <cctype>

namespace naim::controller {

namespace {

std::string TrimCopy(const std::string& value) {
  const auto is_space = [](unsigned char character) { return std::isspace(character) != 0; };
  const auto first = std::ranges::find_if_not(value, is_space);
  const auto last = std::find_if_not(value.rbegin(), value.rend(), is_space).base();
  return first < last ? std::string(first, last) : std::string{};
}

bool IsHostOfAnotherComputer(const std::string& host) {
  if (host.empty() || host == "0.0.0.0" || host == "127.0.0.1" || host == "localhost") {
    return false;
  }
  return host.find_first_of(":/\\") == std::string::npos &&
         std::ranges::none_of(host, [](unsigned char character) {
           return std::isspace(character) != 0 || std::iscntrl(character) != 0;
         });
}

}  // namespace

std::optional<std::string> DirectRuntimeRoutes::HostOf(const std::string& node_name) const {
  if (node_name.empty()) {
    return std::nullopt;
  }
  std::size_t offset = 0;
  while (offset <= routes.size()) {
    const auto separator = std::min(routes.find(',', offset), routes.size());
    const auto entry = routes.substr(offset, separator - offset);
    const auto assignment = entry.find('=');
    if (assignment != std::string::npos && TrimCopy(entry.substr(0, assignment)) == node_name) {
      const auto host = TrimCopy(entry.substr(assignment + 1));
      return IsHostOfAnotherComputer(host) ? std::optional(host) : std::nullopt;
    }
    offset = separator + 1;
  }
  return std::nullopt;
}

}  // namespace naim::controller
