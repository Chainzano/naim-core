#pragma once

#include <string>

#include "naim/controller/app/controller_command_line.h"

namespace naim::controller {

struct ControllerEndpointTarget;

class IRemoteControllerCliService {
 public:
  virtual ~IRemoteControllerCliService() = default;

  virtual int ExecuteCommand(
      const ControllerEndpointTarget& target,
      const std::string& command,
      const ControllerCommandLine& cli) const = 0;
};

}  // namespace naim::controller
