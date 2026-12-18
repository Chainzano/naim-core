#include "naim/runtime/knowledge/client_sync_record_policy.h"

#include <stdexcept>
#include <nlohmann/json.hpp>

namespace naim::knowledge_runtime {
using nlohmann::json;

bool ClientSyncRecordPolicy::IsDeleted(const nlohmann::json& value) const {
  return value.value("deleted", false) || value.value("status", std::string{}) == "deleted" ||
         value.value("tombstone", false);
}

void ClientSyncRecordPolicy::ValidateFields(const nlohmann::json& value, const std::set<std::string>& allowed) const {
  if (!value.is_object()) throw std::invalid_argument("Invalid client sync request");
  for (const auto& [name, item] : value.items()) {
    (void)item;
    if (!allowed.contains(name)) throw std::invalid_argument("Unsupported client sync field");
  }
}

bool ClientSyncRecordPolicy::HasPrivateMarker(const nlohmann::json& record) const {
  if (!record.is_object()) return false;
  for (const auto* key : {"principal_id", "owner_scope", "external_subject_id"}) {
    if (record.contains(key) && record.at(key) != "" && !record.at(key).is_null()) return true;
  }
  if (record.contains("payload") && record.at("payload").is_object()) {
    const auto& payload = record.at("payload");
    if (HasPrivateMarker(payload)) return true;
    if (payload.contains("_maglev_client_record") &&
        HasPrivateMarker(payload.at("_maglev_client_record"))) return true;
  }
  return false;
}

nlohmann::json ClientSyncRecordPolicy::ClientMetadata(nlohmann::json record) const {
  for (const auto* name : {"_sync_hash", "_sync_visibility", "_sync_owner_scope"}) record.erase(name);
  if (record.contains("payload") && record.at("payload").is_object()) {
    record["payload"].erase("_maglev_client_record");
  }
  return record;
}

}  // namespace naim::knowledge_runtime
