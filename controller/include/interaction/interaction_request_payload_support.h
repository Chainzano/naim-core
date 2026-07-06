#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

class InteractionRequestPayloadSupport final {
 public:
  std::string LastUserMessageContent(const nlohmann::json& payload) const;

  std::string CanonicalResponseMode(const std::string& value) const;
};

}  // namespace naim::controller
