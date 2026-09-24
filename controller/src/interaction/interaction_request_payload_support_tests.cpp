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
  const naim::controller::InteractionRequestPayloadSupport support;
  const nlohmann::json request={{"plane_id","company"},{"query","balance"},{"include_graph",true}};
  Expect(support.ApplyKnowledgeScope(nlohmann::json::object(), request,
                                     "anonymous") == request,
         "unscoped callers retain plane context policy");
  auto scoped = support.ApplyKnowledgeScope(
      {{"knowledge_scope_id", "casi.company.test.work"}}, request, "service");
  Expect(scoped["scope_id"]=="casi.company.test.work" && scoped["include_graph"]==false && scoped["query"]=="balance",
      "scope must reach the vault without cross-scope graph metadata");
  for(const auto& invalid:nlohmann::json::array({"", "../management", "*", 42, nullptr, nlohmann::json::array({"x"})})) {
    bool rejected=false;
    try {
      support.ApplyKnowledgeScope({{"knowledge_scope_id", invalid}}, request,
                                  "service");
    } catch (const std::invalid_argument &) {
      rejected = true;
    }
    Expect(rejected,"invalid knowledge scope must not become unrestricted retrieval");
  }
  std::cout<<"ok: interaction-knowledge-scope-boundary\n";
  const std::string owner = "external_subject:sa-123:hash";
  const auto personal =
      support.ApplyKnowledgeScope(nlohmann::json::object(), request, owner);
  Expect(
      personal.at("scope_ids") == nlohmann::json::array({owner}) &&
          !personal.contains("scope_id") &&
          !personal.at("include_graph").get<bool>(),
      "subject context must keep its owner scope and disable graph retrieval");
  const auto combined = support.ApplyKnowledgeScope(
      {{"knowledge_scope_id", "casi.company.test.work"}}, request, owner);
  Expect(combined.at("scope_ids") ==
                 nlohmann::json::array({"casi.company.test.work", owner}) &&
             !combined.contains("scope_id") &&
             !combined.at("include_graph").get<bool>(),
         "subject context must keep both the company role and personal scopes");
  std::cout << "ok: interaction-subject-knowledge-scope-boundary\n";
  return 0;
}
