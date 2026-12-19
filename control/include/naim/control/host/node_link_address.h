#pragma once

#include <optional>
#include <string>

namespace naim::controller {

// The address of a node for links between the parts of a plane
// (naim::PlaneLinkSpec).
class NodeLinkAddress final {
 public:
  // The capabilities of the node with the new address. Empty when there is
  // nothing to change or when `address` is not usable.
  static std::optional<std::string> Update(const std::string& capabilities_json,
                                           const std::string& address);

 private:
  // One IP address that is not a loopback or unspecified address.
  static bool IsUsable(const std::string& address);
};

}  // namespace naim::controller
