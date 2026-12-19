#include "naim/control/settings/controller_node_names.h"

namespace naim::controller {

bool ControllerNodeNames::Contains(const std::string& node_name) const {
  if (node_name.empty() || node_name == "local-hostd" || node_name == "controller-local" ||
      node_name == controller || node_name == node_agent || node_name == host) {
    return true;
  }
  return !host.empty() &&
         node_name.substr(0, node_name.find('.')) == host.substr(0, host.find('.'));
}

}  // namespace naim::controller
