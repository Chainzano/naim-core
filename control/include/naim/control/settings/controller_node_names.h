#pragma once

#include <string>

namespace naim::controller {

// The names of the computer of the control node. A name can be empty.
struct ControllerNodeNames {
  std::string controller;
  // The name of the node agent on the same computer.
  std::string node_agent;
  std::string host;

  // True for an instance that runs on the computer of the control node.
  bool Contains(const std::string& node_name) const;
};

}  // namespace naim::controller
