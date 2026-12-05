#pragma once

#include <string>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace naim {

// One-time change of stored desired-state v2 records to the current placement
// format. It replaces the removed fields:
//   topology, placement.primary_node, <service>.node -> placement.execution_node
//   worker.node, worker.assignments[].node         -> placement.worker_nodes
//   worker.assignments[].gpu_device                -> worker.gpu_device(s)
//   <service>.volumes (one persistent volume)      -> <service>.storage
// A record that has none of these fields stays unchanged.
class StoredPlacementUpgrade final {
 public:
  explicit StoredPlacementUpgrade(sqlite3* db);

  // Changes all plane records in one transaction and returns the number of
  // changed records. A record that cannot be changed stays as it is, and the
  // error goes to stderr.
  int Run();

  // Returns the changed state. Throws std::runtime_error when the state has a
  // removed field that has no equivalent in the current format.
  static nlohmann::json UpgradeState(const nlohmann::json& state);

 private:
  static void MoveVolumesToStorage(nlohmann::json* service, const std::string& where);
  static nlohmann::json ResolveWorkerNodes(nlohmann::json* worker,
                                           const std::string& execution_node,
                                           const std::string& worker_node,
                                           int workers);

  sqlite3* db_;
};

}  // namespace naim
