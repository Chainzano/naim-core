#pragma once

#include <string>

#include "naim/state/container_logging_config.h"

namespace naim {

// The values of a Compose file that come from the computer that makes it.
struct ComposeSettings {
  // The log options of a container that has none of its own.
  ContainerLoggingConfig logging;
  // The address of the controller for the containers. A loopback address has no effect.
  std::string controller_internal_host;
  // The address where the node agent of this computer finds the controller.
  std::string controller_url;
};

}  // namespace naim
