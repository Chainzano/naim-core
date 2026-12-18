#pragma once

#include <optional>
#include <string>

#include "naim/host/cli/hostd_cli_command_dispatcher.h"
#include "naim/host/cli/hostd_command_line.h"

namespace naim::hostd {

class NodeConfigLoader;
class HostdObservationService;
class HostdAssignmentService;

class HostdCli {
 public:
  HostdCli(
      const HostdAssignmentService& assignment_service,
      const HostdObservationService& observation_service);

  int Run(const HostdCommandLine& command_line, const NodeConfigLoader& config_loader, const char* argv0) const;

 private:
  HostdCliCommandDispatcher dispatcher_;
};

}  // namespace naim::hostd
