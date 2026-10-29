#include "naim/knowledge/client_sync_access_codec.h"

#include <algorithm>
#include <stdexcept>
#include <nlohmann/json.hpp>

namespace naim::knowledge {

void ClientSyncAccessCodec::Validate(const ClientSyncAccessContext& context) const {
  const auto valid_text = [](const std::string& value) {
    return !value.empty() && std::none_of(value.begin(), value.end(),
        [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
  };
  if (!valid_text(context.plane_id) || !valid_text(context.owner_scope) ||
      !context.owner_scope.starts_with("external_subject:") ||
      std::any_of(context.selected_knowledge_ids.begin(), context.selected_knowledge_ids.end(),
                  [&](const std::string& id) { return !valid_text(id); })) {
    throw std::invalid_argument("Invalid client sync access context");
  }
}

nlohmann::json ClientSyncAccessCodec::Serialize(const ClientSyncAccessContext& context) const {
  Validate(context);
  return {{"plane_id", context.plane_id}, {"owner_scope", context.owner_scope},
          {"selected_knowledge_ids", context.selected_knowledge_ids},
          {"may_read", context.may_read}, {"may_write", context.may_write},
          {"may_delete", context.may_delete}};
}

ClientSyncAccessContext ClientSyncAccessCodec::FromAuthenticatedJson(const nlohmann::json& value) const {
  if (!value.is_object() || value.size() != 6 ||
      !value.contains("plane_id") || !value.at("plane_id").is_string() ||
      !value.contains("owner_scope") || !value.at("owner_scope").is_string() ||
      !value.contains("selected_knowledge_ids") ||
      !value.at("selected_knowledge_ids").is_array() ||
      !value.contains("may_read") || !value.at("may_read").is_boolean() ||
      !value.contains("may_write") || !value.at("may_write").is_boolean() ||
      !value.contains("may_delete") || !value.at("may_delete").is_boolean()) {
    throw std::invalid_argument("Invalid client sync access context");
  }
  ClientSyncAccessContext context{value.at("plane_id").get<std::string>(),
      value.at("owner_scope").get<std::string>(),
      value.at("selected_knowledge_ids").get<std::vector<std::string>>(),
      value.at("may_read").get<bool>(), value.at("may_write").get<bool>(),
      value.at("may_delete").get<bool>()};
  Validate(context);
  return context;
}

}  // namespace naim::knowledge
