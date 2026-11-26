#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace naim::controller {

class InteractionRequestPayloadSupport final {
 public:
  std::string LastUserMessageContent(const nlohmann::json& payload) const;

  // Adds the knowledge scope of a request to a Knowledge Vault request body:
  // `knowledge_scope_id` of `payload`, the subject scope of an external
  // subject, and `owner_scope` (see KnowledgeOwnerIdentity) for another
  // owner.
  nlohmann::json ApplyKnowledgeScope(const nlohmann::json &payload,
                                     nlohmann::json request,
                                     std::string_view owner_kind,
                                     std::string_view owner_scope = {}) const;

  std::string CanonicalResponseMode(const std::string& value) const;
};

}  // namespace naim::controller
