#pragma once

#include <map>
#include <set>
#include <string>

#include <nlohmann/json_fwd.hpp>

#include "naim/runtime/knowledge/rocksdb_json_repository.h"

namespace naim::knowledge_runtime {

// The part of a vault that a client sync export of one plane can have: the
// records of the plane, its selected records, and the records without a plane.
// The client sync writes its shared records without a plane.
class ClientSyncPlaneFilter final {
 public:
  // Without `plane_only` in the request, all records are visible.
  ClientSyncPlaneFilter(const RocksDbJsonRepository& repository, const nlohmann::json& request);

  bool active() const { return plane_only_; }
  const std::string& plane_id() const { return plane_id_; }
  // The scope of the page cursors. A cursor of one plane is not valid for another.
  std::string CursorScope() const;
  bool BlockVisible(const nlohmann::json& block) const;
  // A relation is visible if no endpoint is a record of another plane. A client
  // can write a relation before its blocks, so a missing block hides nothing.
  bool RelationVisible(const nlohmann::json& relation);

 private:
  bool EndpointVisible(const std::string& block_id);

  const RocksDbJsonRepository& repository_;
  bool plane_only_ = false;
  std::string plane_id_;
  std::set<std::string> selected_knowledge_ids_;
  std::map<std::string, bool> endpoints_;
};

}  // namespace naim::knowledge_runtime
