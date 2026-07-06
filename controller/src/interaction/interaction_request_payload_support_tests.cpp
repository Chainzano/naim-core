#include <iostream>
#include <stdexcept>
#include <string>

#include "interaction/interaction_request_payload_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestLastUserMessage() {
  const naim::controller::InteractionRequestPayloadSupport support;
  const nlohmann::json payload = {
      {"messages",
       nlohmann::json::array(
           {nlohmann::json{{"role", "user"}, {"content", "first"}},
            nlohmann::json{{"role", "assistant"}, {"content", "answer"}},
            nlohmann::json{{"role", "user"}, {"content", "second"}}})}};
  Expect(
      support.LastUserMessageContent(payload) == "second",
      "payload support should return the latest user message");
  std::cout << "ok: interaction-payload-support-last-user-message" << '\n';
}

void TestRawPolicyUserMessage() {
  const naim::controller::InteractionRequestPayloadSupport support;
  const nlohmann::json payload = {
      {"__naim_policy_user_message", "Who are you?"},
      {"messages",
       nlohmann::json::array(
           {nlohmann::json{{"role", "user"}, {"content", "enriched"}}})}};
  Expect(
      support.LastUserMessageContent(payload) == "Who are you?",
      "payload support should prefer the raw policy user message");
  std::cout << "ok: interaction-payload-support-raw-policy-user-message" << '\n';
}

void TestCanonicalResponseMode() {
  const naim::controller::InteractionRequestPayloadSupport support;
  Expect(
      support.CanonicalResponseMode("Very-Long") == "very_long",
      "payload support should lowercase and underscore response modes");
  std::cout << "ok: interaction-payload-support-canonical-response-mode" << '\n';
}

}  // namespace

int interaction_request_payload_support_tests() {
  TestLastUserMessage();
  TestRawPolicyUserMessage();
  TestCanonicalResponseMode();
  return 0;
}
