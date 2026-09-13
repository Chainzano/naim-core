#include "interaction/interaction_request_payload_support.h"

#include <cctype>
#include <stdexcept>

namespace naim::controller {

std::string InteractionRequestPayloadSupport::LastUserMessageContent(
    const nlohmann::json& payload) const {
  if (payload.contains("__naim_policy_user_message") &&
      payload.at("__naim_policy_user_message").is_string()) {
    return payload.at("__naim_policy_user_message").get<std::string>();
  }
  if (!payload.contains("messages") || !payload.at("messages").is_array()) {
    return "";
  }
  const auto& messages = payload.at("messages");
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    if ((*it).is_object() &&
        (*it).value("role", std::string{}) == "user" &&
        (*it).contains("content") &&
        (*it).at("content").is_string()) {
      return (*it).at("content").get<std::string>();
    }
  }
  return "";
}

std::string InteractionRequestPayloadSupport::CanonicalResponseMode(
    const std::string& value) const {
  std::string normalized;
  normalized.reserve(value.size());
  for (unsigned char ch : value) {
    if (ch == '-') {
      normalized.push_back('_');
    } else {
      normalized.push_back(static_cast<char>(std::tolower(ch)));
    }
  }
  return normalized;
}

nlohmann::json InteractionRequestPayloadSupport::ApplyKnowledgeScope(
    const nlohmann::json& payload, nlohmann::json request) const {
  if (!payload.contains("knowledge_scope_id")) {
    return request;
  }
  const auto& scope = payload.at("knowledge_scope_id");
  if (!scope.is_string() || scope.get_ref<const std::string&>().empty() ||
      scope.get_ref<const std::string&>().size() > 200 ||
      scope.get_ref<const std::string&>().find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) {
    throw std::invalid_argument("knowledge_scope_id must be a nonempty scope identifier");
  }
  request["scope_id"] = scope;
  request["include_graph"] = false;
  return request;
}

}  // namespace naim::controller
