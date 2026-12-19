#include "naim/runtime/knowledge/client_sync_plane_write_guard.h"

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/knowledge/knowledge_types.h"

namespace naim::knowledge_runtime {

ClientSyncPlaneWriteGuard::ClientSyncPlaneWriteGuard(const RocksDbJsonRepository& repository,
                                                     const nlohmann::json& request)
    : repository_(repository), filter_(repository, request) {}

std::optional<nlohmann::json> ClientSyncPlaneWriteGuard::Admit(const nlohmann::json& write) const {
  auto record = write.value("payload", nlohmann::json::object());
  if (!filter_.active()) {
    return record;
  }
  const auto id = write.value("entity_id", std::string{});
  if (id.empty()) {
    return std::nullopt;
  }
  return AdmitRecord(write.value("entity_type", std::string{}), id, std::move(record),
                     write.value("operation", std::string{"upsert"}) == "delete");
}

std::optional<nlohmann::json> ClientSyncPlaneWriteGuard::AdmitWrite(const std::string& type,
                                                                    nlohmann::json record) const {
  if (!filter_.active()) {
    return record;
  }
  const auto id = record.find(type == "kv_relation" ? "relation_id" : "block_id");
  if (id != record.end() && !id->is_string()) {
    return std::nullopt;
  }
  const auto value = id == record.end() ? std::string{} : id->get<std::string>();
  return AdmitRecord(type, value, std::move(record), false);
}

bool ClientSyncPlaneWriteGuard::AdmitDelete(const std::string& type, const std::string& id) const {
  return !filter_.active() || AdmitRecord(type, id, nlohmann::json::object(), true).has_value();
}

std::optional<nlohmann::json> ClientSyncPlaneWriteGuard::AdmitRecord(const std::string& type,
                                                                     const std::string& id,
                                                                     nlohmann::json record,
                                                                     bool deleting) const {
  if (PrivateId(id) || !record.is_object()) {
    return std::nullopt;
  }
  try {
    return type == "kv_relation"
               ? AdmitRelation(id, std::move(record), deleting)
               : AdmitBlock(id, std::move(record), deleting);
  } catch (const nlohmann::json::type_error&) {
    return std::nullopt;
  }
}

nlohmann::json ClientSyncPlaneWriteGuard::Refusal(const nlohmann::json& write) {
  return {{"outbox_id", write.value("outbox_id", std::string{})},
          {"entity_type", write.value("entity_type", std::string{})},
          {"entity_id", write.value("entity_id", std::string{})},
          {"operation", write.value("operation", std::string{"upsert"})},
          {"reason", kRefused}};
}

std::optional<nlohmann::json> ClientSyncPlaneWriteGuard::AdmitBlock(const std::string& id,
                                                                    nlohmann::json record,
                                                                    bool deleting) const {
  // The store takes the id from the record, the checks take it from the write.
  if (record.value("block_id", id) != id) {
    return std::nullopt;
  }
  record["block_id"] = id;
  const auto stored = repository_.GetJson("blocks:" + id);
  if (stored.has_value() && !BlockWritable(*stored)) {
    return std::nullopt;
  }
  const auto stored_owner =
      stored.has_value() ? stored->value("owner_plane_id", std::string{}) : std::string{};
  if (deleting) {
    return !stored.has_value() || RelationsDeletable(id, stored_owner.empty())
               ? std::optional(std::move(record))
               : std::nullopt;
  }
  const auto block = naim::knowledge::KnowledgeJsonCodec::BlockFromJson(record);
  const auto knowledge_id =
      block.knowledge_id.empty() ? "knowledge." + id : block.knowledge_id;
  const auto owner = block.owner_plane_id.empty() ? record.value("plane_id", std::string{})
                                                  : block.owner_plane_id;
  if (PrivateBlock(record) || !KnowledgeWritable(knowledge_id) ||
      (!owner.empty() && owner != filter_.plane_id())) {
    return std::nullopt;
  }
  record.erase("plane_id");
  record["owner_plane_id"] = stored.has_value() ? stored_owner : owner;
  return record;
}

std::optional<nlohmann::json> ClientSyncPlaneWriteGuard::AdmitRelation(const std::string& id,
                                                                       nlohmann::json record,
                                                                       bool deleting) const {
  if (record.value("relation_id", id) != id) {
    return std::nullopt;
  }
  record["relation_id"] = id;
  if (PrivateRelation(record)) {
    return std::nullopt;
  }
  if (const auto key = repository_.GetRaw("relations:" + id); key.has_value()) {
    const auto stored = repository_.GetJson(*key);
    if (stored.has_value() && !RelationWritable(*stored)) {
      return std::nullopt;
    }
  }
  if (deleting) {
    return record;
  }
  const auto value = naim::knowledge::KnowledgeJsonCodec::RelationFromJson(record);
  const auto row = [&](const std::string& first, const std::string& last) {
    return first + ":" + value.type + ":" + last + ":" + id;
  };
  if (!RelationWritable(record) ||
      !RowIsFree("edges_out:" + row(value.from_block_id, value.to_block_id), id) ||
      !RowIsFree("edges_in:" + row(value.to_block_id, value.from_block_id), id)) {
    return std::nullopt;
  }
  return record;
}

bool ClientSyncPlaneWriteGuard::RelationsDeletable(const std::string& block_id,
                                                   bool shared) const {
  const auto deletable = [&](const std::string& prefix, const char* endpoint) {
    const auto rows = repository_.ScanJson(prefix + block_id + ":");
    return std::ranges::all_of(rows, [&](const auto& row) {
      const auto& relation = row.second;
      return relation.value(endpoint, std::string{}) != block_id ||
             (!PrivateRelation(relation) && (!shared || RelationWritable(relation)));
    });
  };
  return deletable("edges_out:", "from_block_id") && deletable("edges_in:", "to_block_id");
}

bool ClientSyncPlaneWriteGuard::RowIsFree(const std::string& key,
                                          const std::string& relation_id) const {
  const auto row = repository_.GetJson(key);
  return !row.has_value() || row->value("relation_id", std::string{}) == relation_id;
}

bool ClientSyncPlaneWriteGuard::KnowledgeWritable(const std::string& knowledge_id) const {
  if (PrivateId(knowledge_id) ||
      repository_.GetRaw("client-sync-knowledge-ownership:" + knowledge_id).has_value()) {
    return false;
  }
  // A write of a block moves the head of its knowledge object.
  const auto head = repository_.GetJson("heads:" + knowledge_id);
  const auto block = head.has_value()
      ? repository_.GetJson("blocks:" + head->value("head_block_id", std::string{}))
      : std::nullopt;
  return !block.has_value() || BlockWritable(*block);
}

bool ClientSyncPlaneWriteGuard::BlockWritable(const nlohmann::json& block) const {
  const auto owner = block.value("owner_plane_id", std::string{});
  return !PrivateBlock(block) && (owner.empty() || owner == filter_.plane_id());
}

bool ClientSyncPlaneWriteGuard::RelationWritable(const nlohmann::json& relation) const {
  const auto from = relation.value("from_block_id", std::string{});
  const auto to = relation.value("to_block_id", std::string{});
  if (PrivateRelation(relation)) {
    return false;
  }
  const auto from_block = repository_.GetJson("blocks:" + from);
  const auto to_block = repository_.GetJson("blocks:" + to);
  return (!from_block.has_value() || BlockWritable(*from_block)) &&
         (!to_block.has_value() || filter_.BlockVisible(*to_block));
}

bool ClientSyncPlaneWriteGuard::PrivateRelation(const nlohmann::json& relation) const {
  const auto private_endpoint = [&](const char* endpoint) {
    const auto id = relation.value(endpoint, std::string{});
    const auto block = repository_.GetJson("blocks:" + id);
    return PrivateId(id) || (block.has_value() && PrivateBlock(*block));
  };
  return private_endpoint("from_block_id") || private_endpoint("to_block_id") ||
         !naim::knowledge::RequestProtectedScopes(relation).empty() ||
         repository_.GetRaw("client-sync-relation-ownership:" +
                            relation.value("relation_id", std::string{})).has_value();
}

bool ClientSyncPlaneWriteGuard::PrivateId(std::string_view id) {
  return id.starts_with("skill-data-") || id.starts_with("subject-memory-");
}

bool ClientSyncPlaneWriteGuard::PrivateBlock(const nlohmann::json& block) {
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
