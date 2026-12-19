#pragma once

#include <optional>
#include <string>

#include <nlohmann/json_fwd.hpp>

#include "naim/runtime/knowledge/rocksdb_json_repository.h"

namespace naim::knowledge_runtime {

// Finds a write of a push batch that the store cannot do, before the store
// tries it. So the answer can name the result of each write.
class ClientSyncWriteCheck final {
 public:
  explicit ClientSyncWriteCheck(const RocksDbJsonRepository& repository);

  // Throws if a field that names a write is not text, before the first write.
  void RequireFields(const nlohmann::json& request) const;

  // The reason that the store cannot write the record. Nothing if it can.
  std::optional<std::string> BlockFault(const nlohmann::json& block) const;
  std::optional<std::string> RelationFault(const nlohmann::json& relation) const;

  // The store has the same relation: the client did not get the first answer.
  bool RelationStored(const nlohmann::json& relation) const;

 private:
  std::optional<nlohmann::json> StoredRelation(const std::string& relation_id) const;

  const RocksDbJsonRepository& repository_;
};

}  // namespace naim::knowledge_runtime
