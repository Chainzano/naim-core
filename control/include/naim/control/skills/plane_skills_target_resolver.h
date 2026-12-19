#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "naim/control/infra/runtime_result.h"
#include "naim/control/interaction/interaction_types.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"
#include "naim/state/models.h"

namespace naim::controller {

class PlaneSkillsTargetResolver final {
 public:
  static std::vector<std::pair<std::string, std::string>> DefaultJsonHeaders();
  static const InstanceSpec* FindSkillsInstance(const DesiredState& desired_state);
  // The published port of the first instance of `role` (skills or
  // skill-runner). A loopback port on another node goes through the hostd
  // runtime proxy of that node.
  static std::optional<ControllerEndpointTarget> ResolvePlaneLocalTarget(
      const DesiredState& desired_state,
      const ControllerNodeNames& nodes,
      InstanceRole role = InstanceRole::Skills);
  // `policy` is the hostd runtime proxy policy: "skills" or "skill-runner".
  static RuntimeResult SendPlaneLocalRequest(
      const std::string& db_path,
      const std::string& plane_name,
      const ControllerEndpointTarget& target,
      const std::string& method,
      const std::string& path,
      const std::string& body,
      const std::vector<std::pair<std::string, std::string>>& headers,
      int timeout_ms = 95000,
      const std::string& policy = "skills");
};

}  // namespace naim::controller
