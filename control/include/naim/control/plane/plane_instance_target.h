#pragma once

#include <optional>

#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_endpoint_target.h"
#include "naim/state/models.h"

namespace naim::controller {

// Where the controller reaches an instance of a plane: its first published
// port. A loopback port on another node goes through the runtime proxy of that
// node.
class PlaneInstanceTarget final {
 public:
  static std::optional<ControllerEndpointTarget> Of(const InstanceSpec& instance,
                                                    const ControllerNodeNames& nodes);
};

}  // namespace naim::controller
