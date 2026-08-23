#pragma once

#include <cstdlib>
#include <string>

namespace naim::controller {

inline bool IsControllerLocalNodeName(const std::string& node_name) {
  if (node_name.empty() || node_name == "local-hostd" ||
      node_name == "controller-local") {
    return true;
  }
  if (const char* controller_node = std::getenv("NAIM_CONTROLLER_NODE_NAME");
      controller_node != nullptr && *controller_node != '\0' &&
      node_name == controller_node) {
    return true;
  }
  if (const char* hostd_node = std::getenv("NAIM_HOSTD_NODE_NAME");
      hostd_node != nullptr && *hostd_node != '\0' && node_name == hostd_node) {
    return true;
  }
  if (const char* hostname = std::getenv("HOSTNAME");
      hostname != nullptr && *hostname != '\0') {
    const std::string host_name(hostname);
    if (node_name == host_name) {
      return true;
    }
    const auto host_dot = host_name.find('.');
    const auto node_dot = node_name.find('.');
    if (node_name.substr(0, node_dot) == host_name.substr(0, host_dot)) {
      return true;
    }
  }
  return false;
}

}  // namespace naim::controller
