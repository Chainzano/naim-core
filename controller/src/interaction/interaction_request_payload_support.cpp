#include "interaction/interaction_request_payload_support.h"

#include <cctype>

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

}  // namespace naim::controller
