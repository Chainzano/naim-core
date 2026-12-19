#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "naim/control/host/node_inventory.h"

namespace naim::controller {

// The role that the control node gives to a node.
class NodeRole final {
 public:
  static constexpr const char* kCompute = "compute";
  static constexpr const char* kStorage = "storage";
  static constexpr const char* kIneligible = "ineligible";

  struct Decision {
    std::string role;
    std::string reason;
  };

  // `declared` has the roles that the node asks for. A role needs the hardware
  // for it. An empty list gives the role that the hardware permits.
  static Decision Decide(const NodeInventory& inventory, const nlohmann::json& declared);

  // Throws if `declared` is not a list of the roles compute and storage.
  static void CheckDeclared(const nlohmann::json& declared);

  // A node with the role compute can also keep the files of models and planes.
  static bool PermitsStorage(const NodeInventory& inventory, const std::string& role);
};

}  // namespace naim::controller
