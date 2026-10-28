#pragma once

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::knowledge {

class ClientSyncAccessDenied final : public std::runtime_error {
 public:
  ClientSyncAccessDenied() : std::runtime_error("Client sync access denied") {}
};

// Only the controller creates this context, after account and subject checks.
// HTTP callers cannot establish it without the separate runtime service token.
// A selected knowledge ID grants a read only; it does not grant a write.
struct ClientSyncAccessContext {
  std::string plane_id;
  std::string owner_scope;
  std::vector<std::string> selected_knowledge_ids;
  bool may_read = false;
  bool may_write = false;
  bool may_delete = false;

  void Validate() const {
    const auto valid_text = [](const std::string& value) {
      return !value.empty() && std::none_of(value.begin(), value.end(),
          [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
    };
    if (!valid_text(plane_id) || !valid_text(owner_scope) ||
        !owner_scope.starts_with("external_subject:") ||
        std::any_of(selected_knowledge_ids.begin(), selected_knowledge_ids.end(),
                    [&](const std::string& id) { return !valid_text(id); })) {
      throw std::invalid_argument("Invalid client sync access context");
    }
  }

  nlohmann::json ToJson() const {
    Validate();
    return {{"plane_id", plane_id}, {"owner_scope", owner_scope},
            {"selected_knowledge_ids", selected_knowledge_ids},
            {"may_read", may_read}, {"may_write", may_write},
            {"may_delete", may_delete}};
  }

  static ClientSyncAccessContext FromAuthenticatedJson(const nlohmann::json& value) {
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
    context.Validate();
    return context;
  }
};

}  // namespace naim::knowledge
