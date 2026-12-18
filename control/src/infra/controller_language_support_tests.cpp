#include "naim/control/infra/controller_language_support.h"
#include <iostream>
#include <stdexcept>

int controller_language_support_tests() {
  using Support = naim::controller::ControllerLanguageSupport;
  using nlohmann::json;
  auto expect = [](bool ok) { if (!ok) throw std::runtime_error("language context test failed"); };
  naim::DesiredState state;
  state.interaction = naim::InteractionSettings{};
  state.interaction->follow_user_language = false;
  state.interaction->supported_response_languages = {"en", "ru", "pt", "uk", "de"};
  for (const auto& code : {"ru", "uk", "de", "pt-PT", "ja"}) {
    const auto preferred = Support::ResolveInteractionPreferredLanguage(state,
        {{"preferred_language", code}});
    expect(preferred && *preferred == Support::NormalizeLanguageCode(code));
    const auto context = json::parse(Support::BuildLanguageContext(state, preferred));
    expect(context.at("response_preferences").at("preferred_language") == *preferred);
    expect(context.at("response_preferences").size() == 1);
    expect(!context.at("response_preferences").contains("default_language"));
    expect(!context.at("response_preferences").contains("follow_user_language"));
  }
  expect(Support::ResolveInteractionPreferredLanguage(state, json::object()) == "en");
  state.interaction->follow_user_language = true;
  expect(!Support::ResolveInteractionPreferredLanguage(state, json::object()));
  auto context = json::parse(Support::BuildLanguageContext(state, std::nullopt));
  expect(context["response_preferences"]["preferred_language"].is_null());
  expect(context["response_preferences"]["follow_user_language"] == true);
  std::cout << "ok: configured-language-context-without-language-whitelist\n";
  return 0;
}
