#pragma once

#include <string>

#include "naim/controller/app/controller_command_line.h"
#include "naim/controller/app/remote_controller_cli_service_interface.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

class RemoteControllerCliService : public IRemoteControllerCliService {
 public:
  int ExecuteCommand(
      const ControllerEndpointTarget& target,
      const std::string& command,
      const ControllerCommandLine& cli) const override;

 private:
  int EmitRemoteJsonPayload(const nlohmann::json& payload) const;
  int EmitRemoteControllerActionPayload(const nlohmann::json& payload) const;
};

}  // namespace naim::controller
