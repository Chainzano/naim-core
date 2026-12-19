#pragma once

#include <optional>
#include <string>

namespace naim::controller {

// The nodes that the control node reaches without their runtime proxy: "node=host",
// separated by commas.
struct DirectRuntimeRoutes {
  std::string routes;

  // Empty when the node has no route, or when its host is not an address of
  // another computer.
  std::optional<std::string> HostOf(const std::string& node_name) const;
};

}  // namespace naim::controller
