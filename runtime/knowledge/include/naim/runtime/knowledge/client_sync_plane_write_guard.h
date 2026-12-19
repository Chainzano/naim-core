#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include "naim/runtime/knowledge/client_sync_plane_filter.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"

namespace naim::knowledge_runtime {

// The writes that a client sync push of one plane, and the other limited writes
// on its path, can do. The plane changes its records and the records without a
// plane. A selected record of another plane is read only. Private owner data is
// closed: such a write has no subject with a right to it.
class ClientSyncPlaneWriteGuard final {
 public:
  static constexpr const char* kRefused = "write_refused";

  // Without `plane_only` in the request, all writes are open.
  ClientSyncPlaneWriteGuard(const RocksDbJsonRepository& repository,
                            const nlohmann::json& request);

  bool active() const { return filter_.active(); }
  // The record to write or to delete. Nothing if the write is refused, also if
  // a field has a wrong type. The record keeps the owner plane of the stored
  // record.
  std::optional<nlohmann::json> Admit(const nlohmann::json& write) const;
  // The same for one block or relation. `type` is kv_block or kv_relation. A new
  // record can have no id: the store makes one.
  std::optional<nlohmann::json> AdmitWrite(const std::string& type, nlohmann::json record) const;
  bool AdmitDelete(const std::string& type, const std::string& id) const;
  // One answer for each refused write. It has no data of a stored record.
  static nlohmann::json Refusal(const nlohmann::json& write);

 private:
  std::optional<nlohmann::json> AdmitRecord(const std::string& type, const std::string& id,
                                            nlohmann::json record, bool deleting) const;
  std::optional<nlohmann::json> AdmitBlock(const std::string& id, nlohmann::json record,
                                           bool deleting) const;
  std::optional<nlohmann::json> AdmitRelation(const std::string& id, nlohmann::json record,
                                              bool deleting) const;
  // A delete of a block deletes its relations. The plane can delete a shared
  // block only if it can delete each relation of it.
  bool RelationsDeletable(const std::string& block_id, bool shared) const;
  bool KnowledgeWritable(const std::string& knowledge_id) const;
  bool BlockWritable(const nlohmann::json& block) const;
  // The first block holds the relation. The plane must be able to change it. It
  // must be able to read the other one. A client can write a relation before its
  // blocks, so a missing block refuses nothing.
  bool RelationWritable(const nlohmann::json& relation) const;
  // The ids can have a colon, and the key of a row joins them with a colon. So
  // two relations can have one key.
  bool RowIsFree(const std::string& key, const std::string& relation_id) const;
  bool PrivateRelation(const nlohmann::json& relation) const;
  static bool PrivateId(std::string_view id);
  static bool PrivateBlock(const nlohmann::json& block);

  const RocksDbJsonRepository& repository_;
  ClientSyncPlaneFilter filter_;
};

}  // namespace naim::knowledge_runtime
