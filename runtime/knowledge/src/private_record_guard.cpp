#include "naim/runtime/knowledge/private_record_guard.h"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "naim/runtime/knowledge/knowledge_store_keys.h"

namespace naim::knowledge_runtime {

PrivateRecordGuard::PrivateRecordGuard(const RocksDbJsonRepository& repository,
                                       const nlohmann::json& request)
    : repository_(repository) {
  const auto closed = request.find("private_closed");
  active_ = closed != request.end() && *closed == true;
}

bool PrivateRecordGuard::AdmitWrite(const naim::knowledge::KnowledgeBlock& block) const {
  const auto knowledge_id = KnowledgeStoreKeys::KnowledgeId(block.knowledge_id, block.block_id);
  const auto record = naim::knowledge::KnowledgeJsonCodec::ToJson(block);
  return AdmitHead(knowledge_id, block.block_id) && (!active_ || !IsPrivateBlock(record));
}

bool PrivateRecordGuard::AdmitHead(const std::string& knowledge_id,
                                   const std::string& block_id) const {
  return !active_ || (!IsPrivateStored(block_id) && !IsPrivateKnowledge(knowledge_id));
}

bool PrivateRecordGuard::AdmitPurge(const std::string& block_id) const {
  return !active_ || !IsPrivateStored(block_id);
}

bool PrivateRecordGuard::IsPrivateStored(const std::string& block_id) const {
  const auto block = repository_.GetJson("blocks:" + block_id);
  return IsPrivateId(block_id) || (block.has_value() && IsPrivateBlock(*block));
}

bool PrivateRecordGuard::IsPrivateKnowledge(const std::string& knowledge_id) const {
  if (IsPrivateId(knowledge_id) ||
      repository_.GetRaw("client-sync-knowledge-ownership:" + knowledge_id).has_value()) {
    return true;
  }
  const auto head = repository_.GetJson("heads:" + knowledge_id);
  return head.has_value() && IsPrivateStored(head->value("head_block_id", std::string{}));
}

bool PrivateRecordGuard::IsPrivateId(std::string_view id) {
  return id.starts_with("skill-data-") || id.starts_with("subject-memory-");
}

bool PrivateRecordGuard::IsPrivateBlock(const nlohmann::json& block) {
  const auto type = block.value("type", std::string{});
  const auto scopes = block.value("scope_ids", nlohmann::json::array());
  // The access key of a block joins the scope and the id with a colon. So the
  // kind of a protected scope without its value is refused too.
  return type == "skill_data" || type == "subject_memory" ||
         !naim::knowledge::RequestProtectedScopes(block).empty() ||
         std::ranges::any_of(scopes, [](const nlohmann::json& scope) {
           return scope.is_string() &&
                  naim::knowledge::IsProtectedKnowledgeScope(scope.get<std::string>() + ":");
         });
}

}  // namespace naim::knowledge_runtime
