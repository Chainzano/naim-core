#include "naim/control/host/node_link_address.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <nlohmann/json.hpp>

namespace naim::controller {

using nlohmann::json;

std::optional<std::string> NodeLinkAddress::Update(const std::string& capabilities_json,
                                                   const std::string& address) {
  json capabilities = json::parse(capabilities_json, nullptr, false);
  if (!capabilities.is_object()) {
    capabilities = json::object();
  }
  if (!IsUsable(address) || capabilities.value("link_address", json()) == json(address)) {
    return std::nullopt;
  }
  capabilities["link_address"] = address;
  return capabilities.dump();
}

bool NodeLinkAddress::IsUsable(const std::string& address) {
  in_addr ipv4{};
  in6_addr ipv6{};
  if (inet_pton(AF_INET, address.c_str(), &ipv4) == 1) {
    return !address.starts_with("127.") && address != "0.0.0.0";
  }
  return inet_pton(AF_INET6, address.c_str(), &ipv6) == 1 && address != "::1" &&
         address != "::";
}

}  // namespace naim::controller
