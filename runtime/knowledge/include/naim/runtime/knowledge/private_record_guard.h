#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include "naim/knowledge/knowledge_types.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"

namespace naim::knowledge_runtime {

// Keeps the stored records with a private owner closed for a caller without a
// right to them. Records of other planes stay open.
class PrivateRecordGuard final {
 public:
  // Without `private_closed` in the request, all records are open.
  PrivateRecordGuard(const RocksDbJsonRepository& repository, const nlohmann::json& request);

  // A write of a block replaces the stored block and moves the head of its
  // knowledge object. A new private record is refused too: it would close an
  // open block for all these callers.
  bool AdmitWrite(const naim::knowledge::KnowledgeBlock& block) const;
  bool AdmitHead(const std::string& knowledge_id, const std::string& block_id) const;
  bool AdmitPurge(const std::string& block_id) const;

  static bool IsPrivateId(std::string_view id);
  static bool IsPrivateBlock(const nlohmann::json& block);

 private:
  bool IsPrivateStored(const std::string& block_id) const;
  bool IsPrivateKnowledge(const std::string& knowledge_id) const;

  const RocksDbJsonRepository& repository_;
  bool active_ = false;
};

}  // namespace naim::knowledge_runtime
