#pragma once

#include <optional>

#include <nlohmann/json.hpp>

#include "naim/control/host/node_inventory.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The report of a node: its observation, its peers, its hardware and what its
// program can do. From it the node gets its role.
class NodeReport final {
 public:
  // The registered node with its new role and capabilities. `storage_role` is
  // empty when the choice of the operator stays.
  struct Inventory {
    naim::RegisteredHostRecord host;
    std::optional<bool> storage_role;
  };

  explicit NodeReport(naim::ControllerStore& store);

  // Stores the observation and the peers. `report` is the complete report of
  // the node. Nothing is stored and it throws std::invalid_argument when a
  // value of the report is wrong. The caller stores the inventory. It is empty
  // when the node is not registered.
  std::optional<Inventory> Record(const naim::HostObservation& observation,
                                  const nlohmann::json& report) const;

 private:
  static nlohmann::json CheckedProtocols(const nlohmann::json& report);
  static nlohmann::json Capabilities(const naim::RegisteredHostRecord& host,
                                     const NodeInventory& inventory);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
