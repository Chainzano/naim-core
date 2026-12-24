#include "naim/runtime/knowledge/client_sync_write_check.h"
#include "naim/runtime/knowledge/knowledge_store.h"

#include "naim/knowledge/client_sync_access_codec.h"
#include "naim/runtime/knowledge/client_sync_record_policy.h"
#include "naim/runtime/knowledge/knowledge_store_keys.h"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <rocksdb/write_batch.h>

#include "naim/runtime/knowledge/rocksdb_json_repository.h"
#include "naim/security/crypto_utils.h"

namespace naim::knowledge_runtime {
namespace {
using nlohmann::json;
using Access = naim::knowledge::ClientSyncAccessContext;
using Denied = naim::knowledge::ClientSyncAccessDenied;
}  // namespace

bool KnowledgeStore::ClientSyncBlockOwned(const json& block, const Access& access) const {
  // The data of program skills stays in the plane: client sync never copies
  // or changes it.
  return block.is_object() && block.value("type", std::string{}) != "skill_data" &&
         block.value("owner_plane_id", std::string{}) == access.plane_id &&
         block.value("scope_ids", json::array()) == json::array({access.owner_scope});
}

bool KnowledgeStore::ClientSyncBlockVisible(const json& block, const Access& access) const {
  if (!block.is_object() || ClientSyncRecordPolicy{}.IsDeleted(block)) return false;
  if (ClientSyncBlockOwned(block, access)) return true;
  const auto id = block.value("knowledge_id", std::string{});
  if (std::find(access.selected_knowledge_ids.begin(), access.selected_knowledge_ids.end(), id) ==
          access.selected_knowledge_ids.end() || ClientSyncRecordPolicy{}.HasPrivateMarker(block)) return false;
  // An operator selection does not override a private scope or its existing ACL.
  const auto scopes = block.value("scope_ids", json::array());
  if (!scopes.is_array() || std::any_of(scopes.begin(), scopes.end(), [](const json& scope) {
        return !scope.is_string() || scope.get_ref<const std::string&>().starts_with("external_subject:");
      })) return false;
  return ScopeAllowed(scopes, {access.owner_scope});
}

bool KnowledgeStore::ClientSyncRelationVisible(const json& relation, const Access& access) const {
  if (!relation.is_object() || ClientSyncRecordPolicy{}.IsDeleted(relation)) return false;
  const auto scopes = relation.value("scope_ids", json::array());
  const bool private_relation = scopes == json::array({access.owner_scope});
  if (!private_relation && (ClientSyncRecordPolicy{}.HasPrivateMarker(relation) || !scopes.is_array() ||
      std::any_of(scopes.begin(), scopes.end(), [](const json& scope) {
        return !scope.is_string() || scope.get_ref<const std::string&>().starts_with("external_subject:");
      }) || !ScopeAllowed(scopes, {access.owner_scope}))) return false;
  const auto from = repository_->GetJson("blocks:" + relation.value("from_block_id", std::string{}));
  const auto to = repository_->GetJson("blocks:" + relation.value("to_block_id", std::string{}));
  return from.has_value() && to.has_value() &&
         ClientSyncBlockVisible(*from, access) && ClientSyncBlockVisible(*to, access);
}

json KnowledgeStore::ClientSyncRelationRecord(const json& relation, const Access& access) const {
  const auto id = relation.at("relation_id").get<std::string>();
  const auto owner = repository_->GetJson("client-sync-relation-ownership:" + id);
  if (owner.has_value() && (owner->value("plane_id", std::string{}) != access.plane_id ||
      owner->value("owner_scope", std::string{}) != access.owner_scope)) throw Denied();
  json item;
  if (ClientSyncRecordPolicy{}.IsDeleted(relation)) {
    // A deletion version must not disclose the old endpoints or client metadata.
    item = {{"relation_id", id}, {"deleted", true}};
  } else {
    item = relation;
    const auto prefix = "client-sync-relations:" +
        naim::ComputeSha256Hex(access.plane_id + ":" + access.owner_scope) + ":";
    const auto reference = owner.has_value() ? repository_->GetJson(prefix + id) : std::nullopt;
    if (reference.has_value() && reference->value("relation_id", std::string{}) == id &&
        reference->contains("client_record")) {
      item["payload"] = {{"_maglev_client_record", reference->at("client_record")}};
    }
  }
  item["_sync_visibility"] = "subject";
  item["_sync_hash"] = naim::ComputeSha256Hex(ClientSyncRecordPolicy{}.IsDeleted(relation) ? relation.dump() : item.dump());
  item["_sync_owner_scope"] = access.owner_scope;
  return item;
}

void KnowledgeStore::IndexClientSyncRelationWrite(rocksdb::WriteBatchBase& batch,
    const json& relation, const json& client_record, const Access& access) const {
  naim::knowledge::ClientSyncAccessCodec{}.Validate(access);
  const auto id = relation.at("relation_id").get<std::string>();
  const auto owner = repository_->GetJson("client-sync-relation-ownership:" + id);
  if (owner.has_value() && (owner->value("plane_id", std::string{}) != access.plane_id ||
      owner->value("owner_scope", std::string{}) != access.owner_scope)) throw Denied();
  const auto prefix = "client-sync-relations:" +
      naim::ComputeSha256Hex(access.plane_id + ":" + access.owner_scope) + ":";
  batch.Put(prefix + id, json{{"relation_id", id},
                            {"client_record", ClientSyncRecordPolicy{}.ClientMetadata(client_record)}}.dump());
  batch.Put("client-sync-relation-ownership:" + id,
      json{{"plane_id", access.plane_id}, {"owner_scope", access.owner_scope}}.dump());
}

void KnowledgeStore::IndexClientSyncBlockDeletion(rocksdb::WriteBatch& batch,
    const json& block) const {
  const auto scopes = block.value("scope_ids", json::array());
  const auto plane = block.value("owner_plane_id", std::string{});
  if (plane.empty() || !scopes.is_array() || scopes.size() != 1 ||
      !scopes.front().is_string() ||
      !scopes.front().get_ref<const std::string&>().starts_with("external_subject:")) return;
  Access access{plane, scopes.front().get<std::string>(), {}, false, false, false};
  naim::knowledge::ClientSyncAccessCodec{}.Validate(access);
  const auto owner = json{{"plane_id", plane}, {"owner_scope", access.owner_scope}};
  const auto prefix = "client-sync-block-deletions:" +
      naim::ComputeSha256Hex(plane + ":" + access.owner_scope) + ":";
  batch.Put(prefix + block.at("block_id").get<std::string>(),
            json{{"block_id", block.at("block_id")}}.dump());
  const auto id = block.value("knowledge_id", std::string{});
  // A deletion keeps the owner of the knowledge object, also another owner.
  const auto key = "client-sync-knowledge-ownership:" + id;
  if (!id.empty() && !repository_->GetRaw(key).has_value()) batch.Put(key, owner.dump());
}

void KnowledgeStore::IndexClientSyncRelationDeletion(rocksdb::WriteBatch& batch,
    const json& relation) const {
  const auto id = relation.at("relation_id").get<std::string>();
  const auto owner = repository_->GetJson("client-sync-relation-ownership:" + id);
  if (!owner.has_value()) return;  // No plane inference or legacy admission.
  Access access{owner->at("plane_id").get<std::string>(),
                owner->at("owner_scope").get<std::string>(), {}, false, false, false};
  naim::knowledge::ClientSyncAccessCodec{}.Validate(access);
  if (relation.value("scope_ids", json::array()) != json::array({access.owner_scope})) return;
  const auto prefix = "client-sync-relations:" +
      naim::ComputeSha256Hex(access.plane_id + ":" + access.owner_scope) + ":";
  batch.Put(prefix + id, json{{"relation_id", id}, {"deleted", true}}.dump());
}

std::string KnowledgeStore::ClientSyncFingerprint(const Access& access) const {
  return naim::ComputeSha256Hex(naim::knowledge::ClientSyncAccessCodec{}.Serialize(access).dump());
}

json KnowledgeStore::ClientSyncDecodeCursor(const std::string& cursor,
    const std::string& scope, const std::string& kind) const {
  if (cursor.empty()) return json::object();
  try {
    const auto bytes = naim::DecodeBytesBase64(cursor);
    const auto wire = json::parse(bytes.begin(), bytes.end());
    ClientSyncRecordPolicy{}.ValidateFields(wire, {"nonce", "ciphertext"});
    const naim::EncryptedEnvelope envelope{wire.at("nonce").get<std::string>(),
                                         wire.at("ciphertext").get<std::string>()};
    return json::parse(naim::DecryptEnvelopeBase64(envelope,
        repository_->GetRaw("meta:client_sync_cursor_key").value(), scope + ":" + kind));
  } catch (const std::exception&) {
    throw std::invalid_argument("Invalid scoped client sync cursor");
  }
}

std::string KnowledgeStore::ClientSyncEncodeCursor(const json& position,
    const std::string& scope, const std::string& kind) const {
  const auto envelope = naim::EncryptEnvelopeBase64(position.dump(),
      repository_->GetRaw("meta:client_sync_cursor_key").value(), scope + ":" + kind);
  const auto text = json{{"nonce", envelope.nonce_base64},
                         {"ciphertext", envelope.ciphertext_base64}}.dump();
  return naim::EncodeBytesBase64(std::vector<unsigned char>(text.begin(), text.end()));
}

json KnowledgeStore::ClientSyncExport(const json& payload, const Access& access) const {
  std::lock_guard lock(mutation_mutex_);
  const auto sync_identity = naim::knowledge::ClientSyncAccessCodec{}.SyncIdentity(access);
  if (!access.may_read) throw Denied();
  ClientSyncRecordPolicy{}.ValidateFields(payload, {"include_blocks", "include_relations", "limit", "block_start_after", "relation_start_after"});
  const auto limit = std::clamp<std::size_t>(payload.value("limit", std::size_t{500}), 1, 1000);
  const auto scope = ClientSyncFingerprint(access);
  json blocks = json::array(), relations = json::array();
  auto block_position = ClientSyncDecodeCursor(payload.value("block_start_after", std::string{}), scope, "blocks");
  auto relation_position = ClientSyncDecodeCursor(payload.value("relation_start_after", std::string{}), scope, "relations");
  std::vector<std::string> shared_blocks;
  for (const auto& id : access.selected_knowledge_ids) {
    const auto head = repository_->GetJson("heads:" + id);
    if (!head.has_value()) continue;
    const auto block = repository_->GetJson("blocks:" + head->value("head_block_id", std::string{}));
    if (block.has_value() && ClientSyncBlockVisible(*block, access) && !ClientSyncBlockOwned(*block, access)) {
      shared_blocks.push_back(block->at("block_id").get<std::string>());
    }
  }
  bool blocks_complete = !payload.value("include_blocks", true);
  if (!blocks_complete) {
    std::size_t remaining = limit;
    bool private_complete = block_position.value("private_complete", false);
    if (!private_complete) {
      const auto prefix = "acl:" + access.owner_scope + ":";
      const auto rows = repository_->ScanJsonPage(prefix, block_position.value("after", std::string{}), remaining);
      for (const auto& [key, reference] : rows) {
        block_position["after"] = key;
        const auto block = repository_->GetJson("blocks:" + reference.at("block_id").get<std::string>());
        if (block.has_value() && ClientSyncBlockOwned(*block, access) && !ClientSyncRecordPolicy{}.IsDeleted(*block)) {
          auto item = *block;
          item["_sync_hash"] = naim::ComputeSha256Hex(block->dump());
          item["_sync_visibility"] = "subject";
          item["_sync_owner_scope"] = access.owner_scope;
          blocks.push_back(std::move(item));
        }
      }
      remaining -= rows.size();
      private_complete = rows.size() < limit;
      block_position["private_complete"] = private_complete;
    }
    bool deleted_complete = block_position.value("deleted_complete", false);
    if (private_complete && !deleted_complete && remaining > 0) {
      const auto prefix = "client-sync-block-deletions:" +
          naim::ComputeSha256Hex(access.plane_id + ":" + access.owner_scope) + ":";
      const auto rows = repository_->ScanJsonPage(prefix,
          block_position.value("deleted_after", std::string{}), remaining);
      for (const auto& [key, reference] : rows) {
        block_position["deleted_after"] = key;
        const auto block = repository_->GetJson("blocks:" + reference.at("block_id").get<std::string>());
        if (block.has_value() && ClientSyncBlockOwned(*block, access) && ClientSyncRecordPolicy{}.IsDeleted(*block)) {
          blocks.push_back({{"block_id", block->at("block_id")}, {"deleted", true},
                            {"_sync_visibility", "subject"},
                            {"_sync_owner_scope", access.owner_scope},
                            {"_sync_hash", naim::ComputeSha256Hex(block->dump())}});
        }
      }
      deleted_complete = rows.size() < remaining;
      remaining -= rows.size();
      block_position["deleted_complete"] = deleted_complete;
    }
    auto selected = block_position.value("shared_index", std::size_t{0});
    while (private_complete && deleted_complete && remaining > 0 && selected < shared_blocks.size()) {
      const auto block = repository_->GetJson("blocks:" + shared_blocks[selected++]);
      --remaining;
      if (block.has_value() && ClientSyncBlockVisible(*block, access)) {
        auto item = *block;
        item["_sync_hash"] = naim::ComputeSha256Hex(block->dump());
        item["_sync_visibility"] = "shared";
        blocks.push_back(std::move(item));
      }
    }
    block_position["shared_index"] = selected;
    blocks_complete = private_complete && deleted_complete && selected >= shared_blocks.size();
  }
  bool relations_complete = !payload.value("include_relations", true);
  if (!relations_complete) {
    std::size_t remaining = limit;
    bool private_complete = relation_position.value("private_complete", false);
    if (!private_complete) {
      const auto prefix = "client-sync-relations:" + naim::ComputeSha256Hex(access.plane_id + ":" + access.owner_scope) + ":";
      const auto rows = repository_->ScanJsonPage(prefix, relation_position.value("after", std::string{}), remaining);
      for (const auto& [key, reference] : rows) {
        relation_position["after"] = key;
        const auto primary = repository_->GetRaw("relations:" + reference.at("relation_id").get<std::string>());
        const auto relation = primary.has_value() ? repository_->GetJson(*primary)
            : repository_->GetJson("tombstones:relations:" + reference.at("relation_id").get<std::string>());
        if (reference.value("deleted", false) && relation.has_value() && ClientSyncRecordPolicy{}.IsDeleted(*relation) &&
            relation->value("scope_ids", json::array()) == json::array({access.owner_scope})) {
          relations.push_back(ClientSyncRelationRecord(*relation, access));
        } else if (relation.has_value() && ClientSyncRelationVisible(*relation, access)) {
          relations.push_back(ClientSyncRelationRecord(*relation, access));
        }
      }
      remaining -= rows.size();
      private_complete = rows.size() < limit;
      relation_position["private_complete"] = private_complete;
    }
    auto selected = relation_position.value("shared_index", std::size_t{0});
    auto after = relation_position.value("shared_after", std::string{});
    while (private_complete && remaining > 0 && selected < shared_blocks.size()) {
      const auto prefix = "edges_out:" + shared_blocks[selected] + ":";
      const auto budget = remaining;
      const auto rows = repository_->ScanJsonPage(prefix, after, budget);
      for (const auto& [key, relation] : rows) {
        after = key;
        if (relation.value("scope_ids", json::array()) != json::array({access.owner_scope}) &&
            ClientSyncRelationVisible(relation, access)) {
          auto item = relation;
          item["_sync_hash"] = naim::ComputeSha256Hex(relation.dump());
          item["_sync_visibility"] = "shared";
          relations.push_back(std::move(item));
          --remaining;
        }
      }
      if (rows.size() < budget) {
        ++selected;
        after.clear();
      }
    }
    relation_position["shared_index"] = selected;
    relation_position["shared_after"] = after;
    relations_complete = private_complete && selected >= shared_blocks.size();
  }
  const auto page_hash = naim::ComputeSha256Hex(json{{"blocks", blocks}, {"relations", relations}}.dump());
  return {{"status", "ok"}, {"subject_handle", access.owner_scope},
          {"sync_identity", sync_identity},
          {"revision", {{"mode", "scoped_page"}, {"fingerprint", page_hash}}},
          {"limit", limit}, {"blocks", blocks}, {"relations", relations},
          {"block_next_cursor", blocks_complete ? "" : ClientSyncEncodeCursor(block_position, scope, "blocks")},
          {"relation_next_cursor", relations_complete ? "" : ClientSyncEncodeCursor(relation_position, scope, "relations")},
          {"blocks_complete", blocks_complete}, {"relations_complete", relations_complete},
          {"coverage", {{"legacy_admission_pending", repository_->GetRaw("meta:client_sync_legacy_admission_pending").value_or("1") != "0"}}}};
}

json KnowledgeStore::ClientSyncPush(const json& payload, const Access& access) {
  std::lock_guard lock(mutation_mutex_);
  const auto sync_identity = naim::knowledge::ClientSyncAccessCodec{}.SyncIdentity(access);
  ClientSyncRecordPolicy{}.ValidateFields(payload,
                                          {"writes", "protocol_version"});
  if (payload.value("protocol_version", 0) != 2)
    throw std::invalid_argument(
        "Subject knowledge sync requires protocol version 2");
  if (!payload.contains("writes") || !payload.at("writes").is_array()) {
    throw std::invalid_argument("Client sync writes must be an array");
  }
  const ClientSyncWriteCheck write_check(*repository_);
  write_check.RequireFields(payload);
  // New block records can precede their relations in the same existing batch.
  std::map<std::string, json> staged_blocks;
  for (const auto& write : payload.at("writes")) {
    if (write.is_object() && write.value("entity_type", std::string{}) == "kv_block") {
      auto proposed = write.value("payload", json::object());
      if (!proposed.is_object()) throw std::invalid_argument("Invalid client sync payload");
      proposed["owner_plane_id"] = access.plane_id;
      proposed["scope_ids"] = json::array({access.owner_scope});
      if (write.value("operation", std::string{"upsert"}) == "delete") proposed["deleted"] = true;
      staged_blocks[write.at("entity_id").get<std::string>()] = std::move(proposed);
    }
  }
  const auto endpoint_visible = [&](const std::string& id) {
    if (const auto found = staged_blocks.find(id); found != staged_blocks.end()) {
      return ClientSyncBlockVisible(found->second, access);
    }
    const auto block = repository_->GetJson("blocks:" + id);
    return block.has_value() && ClientSyncBlockVisible(*block, access);
  };
  // The record that the store writes for a block of the account.
  const auto account_block = [&](const std::string& id, const json& incoming) {
    auto block = incoming;
    block["block_id"] = id;
    block["knowledge_id"] =
        KnowledgeStoreKeys::KnowledgeId(incoming.value("knowledge_id", id), id);
    block["owner_plane_id"] = access.plane_id;
    block["scope_ids"] = json::array({access.owner_scope});
    auto data = incoming.value("payload", json::object());
    if (!data.is_object()) data = {{"value", data}};
    data["_maglev_client_record"] = ClientSyncRecordPolicy{}.ClientMetadata(incoming);
    block["payload"] = std::move(data);
    block["version_id"] = NewId("v");
    block.erase("expected_version_id");
    return block;
  };
  // Validate the full batch before a conflict payload or a mutation can escape.
  for (const auto& write : payload.at("writes")) {
    ClientSyncRecordPolicy{}.ValidateFields(write, {"outbox_id", "entity_type", "entity_id", "operation", "base_hash", "payload"});
    const auto id = write.at("entity_id").get<std::string>();
    const auto type = write.at("entity_type").get<std::string>();
    const auto operation = write.value("operation", std::string{"upsert"});
    if (id.empty() || (type != "kv_block" && type != "kv_relation") ||
        (operation != "upsert" && operation != "delete") ||
        (operation == "delete" ? !access.may_delete : !access.may_write)) throw Denied();
    const auto incoming = write.value("payload", json::object());
    if (!incoming.is_object()) throw std::invalid_argument("Invalid client sync payload");
    // Only the form of a write can refuse the batch here. A fault that depends
    // on a stored record is a conflict, after the check of its owner.
    const auto outbox_id = write.find("outbox_id");
    if (outbox_id == write.end() || !outbox_id->is_string() ||
        (operation == "upsert" &&
         (type == "kv_block"
              ? write_check.BlockFault(account_block(id, incoming)) == "invalid_block"
              : write_check.RelationFault(incoming) == "invalid_relation"))) {
      throw std::invalid_argument("Invalid client sync write");
    }
    if (type == "kv_block") {
      const auto current = repository_->GetJson("blocks:" + id);
      if (current.has_value() && !ClientSyncBlockOwned(*current, access)) throw Denied();
      if (operation == "upsert") {
        if (incoming.value("block_id", id) != id || incoming.value("type", json()) == "skill_data") {
          throw Denied();
        }
        const auto knowledge_id =
            account_block(id, incoming).at("knowledge_id").get<std::string>();
        const auto owner = repository_->GetJson("client-sync-knowledge-ownership:" + knowledge_id);
        if (owner.has_value() && (owner->value("plane_id", std::string{}) != access.plane_id ||
            owner->value("owner_scope", std::string{}) != access.owner_scope)) throw Denied();
        const auto head = repository_->GetJson("heads:" + knowledge_id);
        const auto target = head.has_value() ? repository_->GetJson("blocks:" + head->value("head_block_id", std::string{})) : std::nullopt;
        if (target.has_value() && !ClientSyncBlockOwned(*target, access)) throw Denied();
      } else if (current.has_value()) {
        // DeleteBlock removes all stored edges, including invalid old edges
        // whose other endpoint is deleted. Admit that exact set, not Neighbors.
        for (const auto& prefix : {"edges_out:" + id + ":", "edges_in:" + id + ":"}) {
          for (const auto& [key, relation] : repository_->ScanJson(prefix)) {
            (void)key;
            if (relation.value("scope_ids", json::array()) != json::array({access.owner_scope}) ||
                !ClientSyncRelationVisible(relation, access)) throw Denied();
          }
        }
      }
    } else {
      const auto primary = repository_->GetRaw("relations:" + id);
      const auto current = primary.has_value() ? repository_->GetJson(*primary)
          : repository_->GetJson("tombstones:relations:" + id);
      const auto owner = repository_->GetJson("client-sync-relation-ownership:" + id);
      if (owner.has_value() && (owner->value("plane_id", std::string{}) != access.plane_id ||
          owner->value("owner_scope", std::string{}) != access.owner_scope)) throw Denied();
      if (current.has_value() && (current->value("scope_ids", json::array()) != json::array({access.owner_scope}) ||
          (ClientSyncRecordPolicy{}.IsDeleted(*current) ? !owner.has_value() : !ClientSyncRelationVisible(*current, access)))) throw Denied();
      if (operation == "upsert") {
        if (incoming.value("relation_id", id) != id) throw Denied();
        if (!endpoint_visible(incoming.value("from_block_id", std::string{})) ||
            !endpoint_visible(incoming.value("to_block_id", std::string{}))) throw Denied();
      }
    }
  }
  json accepted = json::array(), conflicts = json::array();
  json accepted_versions = json::array();
  // Persist new block endpoints before relations, independent of outbox order.
  for (const auto* selected_type : {"kv_block", "kv_relation"}) {
    for (const auto& write : payload.at("writes")) {
      if (write.at("entity_type") != selected_type) continue;
      const auto id = write.at("entity_id").get<std::string>();
      const auto type = write.at("entity_type").get<std::string>();
      const auto operation = write.value("operation", std::string{"upsert"});
      const auto outbox_id = write.at("outbox_id").get<std::string>();
      const auto incoming = write.value("payload", json::object());
      const auto primary = type == "kv_relation" ? repository_->GetRaw("relations:" + id) : std::optional<std::string>{"blocks:" + id};
      const auto current = primary.has_value() ? repository_->GetJson(*primary)
          : (type == "kv_relation" ? repository_->GetJson("tombstones:relations:" + id) : std::nullopt);
      const auto base_hash = write.value("base_hash", std::string{});
      const auto current_record = current.has_value() && type == "kv_relation"
          ? ClientSyncRelationRecord(*current, access) : current.value_or(json::object());
      const auto current_hash = type == "kv_relation" && current.has_value()
          ? current_record.at("_sync_hash").get<std::string>() : naim::ComputeSha256Hex(current_record.dump());
      const bool outdated =
          current.has_value() && !base_hash.empty() && current_hash != base_hash;
      if (outdated || (type == "kv_block" && operation == "upsert" &&
                       write_check.BlockFault(account_block(id, incoming)).has_value())) {
        auto remote = access.may_read ? current_record : json::object();
        if (access.may_read) {
          remote["_sync_visibility"] = "subject";
          remote["_sync_owner_scope"] = access.owner_scope;
          remote["_sync_hash"] = current_hash;
        }
        conflicts.push_back({{"outbox_id", outbox_id}, {"entity_type", type}, {"entity_id", id},
                             {"operation", operation},
                             {"reason", outdated ? "remote_changed" : "knowledge_changed"},
                             {"local_payload", incoming}, {"remote_payload", remote}});
        continue;
      }
      if (operation == "delete") {
        if (current.has_value() && !ClientSyncRecordPolicy{}.IsDeleted(*current)) {
          if (type == "kv_block") {
            DeleteBlock(id, {{"reason", "subject client sync delete"}});
          } else {
            DeleteRelation(id, {{"reason", "subject client sync delete"}});
          }
        }
      } else if (type == "kv_block") {
        const auto block = account_block(id, incoming);
        WriteBlockRecord(block);
        repository_->PutJson("client-sync-knowledge-ownership:" + block.at("knowledge_id").get<std::string>(),
            {{"plane_id", access.plane_id}, {"owner_scope", access.owner_scope}});
      } else {
        // A block update can conflict after batch admission. Check the persisted
        // endpoints again before accepting a relation to a skipped resurrection.
        const auto from = repository_->GetJson("blocks:" + incoming.value("from_block_id", std::string{}));
        const auto to = repository_->GetJson("blocks:" + incoming.value("to_block_id", std::string{}));
        if (!from.has_value() || !to.has_value() ||
            !ClientSyncBlockVisible(*from, access) || !ClientSyncBlockVisible(*to, access)) {
          conflicts.push_back({{"outbox_id", outbox_id}, {"entity_type", type}, {"entity_id", id},
                               {"operation", operation}, {"reason", "endpoint_changed"},
                               {"local_payload", incoming}, {"remote_payload", json::object()}});
          continue;
        }
        auto relation = incoming;
        relation["relation_id"] = id;
        WriteRelationWithAccess(relation, &access);
      }
      const auto stored_primary =
          type == "kv_relation" ? repository_->GetRaw("relations:" + id)
                                : std::optional<std::string>{"blocks:" + id};
      const auto stored =
          stored_primary.has_value()
              ? repository_->GetJson(*stored_primary)
              : repository_->GetJson("tombstones:relations:" + id);
      const auto stored_record = stored.has_value() && type == "kv_relation"
                                     ? ClientSyncRelationRecord(*stored, access)
                                     : stored.value_or(json::object());
      const auto stored_hash =
          type == "kv_relation" && stored.has_value()
              ? stored_record.at("_sync_hash").get<std::string>()
              : naim::ComputeSha256Hex(stored_record.dump());
      accepted_versions.push_back({{"outbox_id", outbox_id},
                                   {"entity_type", type},
                                   {"entity_id", id},
                                   {"hash", stored_hash}});
      accepted.push_back(outbox_id);
    }
  }
  return {
      {"status", conflicts.empty() ? "ok" : "conflicts"},
      {"subject_handle", access.owner_scope},
      {"sync_identity", sync_identity},
      {"accepted_outbox_ids", accepted},
      {"accepted_versions", accepted_versions},
      {"conflicts", conflicts},
      {"revision",
       {{"mode", "subject_write"}, {"owner", ClientSyncFingerprint(access)}}}};
}

}  // namespace naim::knowledge_runtime
