#pragma once

#include "naim/api/server/control_node_options.h"

namespace naim::controller {

// The server of the role control: the HTTP API, the MCP endpoint and the
// background services. A program makes one object and calls Serve.
class ControlNode final {
 public:
  explicit ControlNode(ControlNodeOptions options);

  // Blocks until a stop signal. The result is the exit code.
  int Serve() const;
  // Only the Skills Factory. The role control contains it.
  int ServeSkillsFactory() const;

 private:
  ControlNodeOptions options_;
};

}  // namespace naim::controller
