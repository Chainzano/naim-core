#pragma once

#include <chrono>
#include <stop_token>

#include "naim/api/server/control_node_options.h"

namespace naim::controller {

// The server of the role control: the HTTP API, the MCP endpoint and the
// background services. A program makes one object and calls Serve.
class ControlNode final {
 public:
  explicit ControlNode(ControlNodeOptions options);

  // The time that a program gives Serve after the stop: the limit of StopSignal.
  // It is less than the 10 seconds that Docker gives a container.
  static constexpr std::chrono::seconds kStopLimit{8};

  // Blocks until another thread requests a stop, for example StopSignal. Then it
  // closes the connections without a request, gives the open requests 3 seconds
  // and closes their connections too. It returns when no request uses an object
  // of the server. A request that waits for another computer can make this longer.
  // The result is the exit code.
  int Serve(std::stop_token stop) const;
  // Only the Skills Factory. The role control contains it.
  int ServeSkillsFactory(std::stop_token stop) const;

 private:
  ControlNodeOptions options_;
};

}  // namespace naim::controller
