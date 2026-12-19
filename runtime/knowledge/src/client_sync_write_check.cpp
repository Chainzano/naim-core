#include "naim/runtime/knowledge/client_sync_write_check.h"

#include <stdexcept>

#include <nlohmann/json.hpp>

#include "naim/knowledge/knowledge_types.h"
#include "naim/runtime/knowledge/knowledge_store_keys.h"

namespace naim::knowledge_runtime {

using naim::knowledge::KnowledgeJsonCodec;

ClientSyncWriteCheck::ClientSyncWriteCheck(const RocksDbJsonRepository& repository)
    : repository_(repository) {}

void ClientSyncWriteCheck::RequireFields(const nlohmann::json& request) const {
  for (const auto& write : request.value("writes", nlohmann::json::array())) {
    if (!write.is_object()) {
      continue;
    }
    for (const auto* name : {"outbox_id", "entity_type", "entity_id", "operation", "base_hash"}) {
      if (const auto field = write.find(name); field != write.end() && !field->is_string()) {
        throw std::invalid_argument(std::string("Client sync field must be text: ") + name);
      }
    }
  }
}

std::optional<std::string> ClientSyncWriteCheck::BlockFault(const nlohmann::json& block) const {
  naim::knowledge::KnowledgeBlock value;
  try {
    value = KnowledgeJsonCodec::BlockFromJson(block);
  } catch (const nlohmann::json::exception&) {
    return "invalid_block";
  }
  if ((value.text_index_mode != "full" && value.text_index_mode != "none") ||
      (block.contains("expected_version_id") && !block.at("expected_version_id").is_string())) {
    return "invalid_block";
  }
  if (value.block_id.empty()) {
    return std::nullopt;
  }
  const auto knowledge_id = KnowledgeStoreKeys::KnowledgeId(value.knowledge_id, value.block_id);
  const auto stored = repository_.GetJson("blocks:" + value.block_id);
  if (stored.has_value() && stored->value("knowledge_id", std::string{}) != knowledge_id) {
    return "knowledge_changed";
  }
  return std::nullopt;
}

std::optional<std::string> ClientSyncWriteCheck::RelationFault(
    const nlohmann::json& relation) const {
  naim::knowledge::KnowledgeRelation value;
  try {
    value = KnowledgeJsonCodec::RelationFromJson(relation);
  } catch (const nlohmann::json::exception&) {
    return "invalid_relation";
  }
  if (value.from_block_id.empty() || value.to_block_id.empty()) {
    return "invalid_relation";
  }
  if (!value.relation_id.empty() &&
      repository_.GetRaw("relations:" + value.relation_id).has_value()) {
    return "relation_exists";
  }
  return std::nullopt;
}

bool ClientSyncWriteCheck::RelationStored(const nlohmann::json& relation) const {
  naim::knowledge::KnowledgeRelation sent;
  try {
    sent = KnowledgeJsonCodec::RelationFromJson(relation);
  } catch (const nlohmann::json::exception&) {
    return false;
  }
  const auto record = StoredRelation(sent.relation_id);
  if (!record.has_value()) {
    return false;
  }
  const auto stored = KnowledgeJsonCodec::RelationFromJson(*record);
  return stored.from_block_id == sent.from_block_id && stored.to_block_id == sent.to_block_id &&
         stored.type == sent.type && stored.confidence == sent.confidence &&
         stored.scope_ids == sent.scope_ids;
}

std::optional<nlohmann::json> ClientSyncWriteCheck::StoredRelation(
    const std::string& relation_id) const {
  const auto key = repository_.GetRaw("relations:" + relation_id);
  return key.has_value() ? repository_.GetJson(*key) : std::nullopt;
}

}  // namespace naim::knowledge_runtime
