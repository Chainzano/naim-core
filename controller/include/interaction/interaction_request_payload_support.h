#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace naim::controller {

class InteractionRequestPayloadSupport final {
 public:
  std::string LastUserMessageContent(const nlohmann::json& payload) const;

  nlohmann::json ApplyKnowledgeScope(const nlohmann::json &payload,
                                     nlohmann::json request,
                                     std::string_view owner_kind) const;

  std::string CanonicalResponseMode(const std::string& value) const;
};

}  // namespace naim::controller
