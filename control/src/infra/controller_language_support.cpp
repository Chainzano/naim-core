#include "naim/control/infra/controller_language_support.h"

#include <cctype>

namespace naim::controller {

std::string ControllerLanguageSupport::NormalizeLanguageCode(const std::string& value) {
  std::string normalized;
  normalized.reserve(value.size());
  for (unsigned char ch : value) {
    normalized.push_back(ch == '-' ? '_' : static_cast<char>(std::tolower(ch)));
  }
  return normalized;
}

std::optional<std::string> ControllerLanguageSupport::ResolveInteractionPreferredLanguage(
    const naim::DesiredState& desired_state, const nlohmann::json& payload) {
  if (payload.contains("preferred_language") && payload.at("preferred_language").is_string()) {
    const auto language = NormalizeLanguageCode(payload.at("preferred_language").get<std::string>());
    if (!language.empty())
      return language;
  }
  if (desired_state.interaction && !desired_state.interaction->follow_user_language &&
      !desired_state.interaction->default_response_language.empty())
    return NormalizeLanguageCode(desired_state.interaction->default_response_language);
  return std::nullopt;
}

std::string ControllerLanguageSupport::BuildLanguageContext(
    const naim::DesiredState& desired_state,
    const std::optional<std::string>& preferred_language) {
  nlohmann::json preferences = {
      {"preferred_language", preferred_language ? nlohmann::json(*preferred_language) : nullptr}};
  if (!preferred_language.has_value() && desired_state.interaction) {
    const auto& settings = *desired_state.interaction;
    preferences["default_language"] = settings.default_response_language;
    preferences["follow_user_language"] = settings.follow_user_language;
    preferences["supported_languages"] = settings.supported_response_languages;
  }
  return nlohmann::json{{"response_preferences", preferences}}.dump();
}

} // namespace naim::controller
