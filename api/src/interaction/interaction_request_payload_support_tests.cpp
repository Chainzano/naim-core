#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/api/interaction/interaction_http_service.h"
#include "naim/control/interaction/interaction_request_payload_support.h"
#include "naim/control/knowledge/knowledge_owner_identity.h"
#include "naim/security/crypto_utils.h"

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

  using Identity = naim::controller::KnowledgeOwnerIdentity;
  Expect(Identity::OwnerKey("user", 7) == "user:7" &&
             Identity::OwnerKey("user", std::nullopt).empty() &&
             Identity::OwnerKey("anonymous", std::nullopt).empty() &&
             Identity::OwnerKey("service_account:", std::nullopt).empty() &&
             Identity::OwnerKey("service_account:sa-1", std::nullopt) == "service_account:sa-1" &&
             Identity::OwnerKey("secured_connection:abc", std::nullopt) ==
                 "secured_connection:abc" &&
             Identity::OwnerKey(owner, std::nullopt) == owner,
         "owner keys name users, service accounts, secured connections and subjects");
  const std::string secret(64, 's');
  const auto user_scope = Identity::OwnerScope(secret, "company", "user", 7);
  Expect(user_scope == "owner:" + naim::ComputeHmacSha256Hex(secret, "owner\ncompany\nuser:7") &&
             user_scope != Identity::OwnerScope(secret, "other", "user", 7) &&
             user_scope != Identity::OwnerScope(secret, "company", "user", 8) &&
             user_scope != Identity::OwnerScope(std::string(64, 't'), "company", "user", 7) &&
             Identity::OwnerScope(secret, "company", owner, std::nullopt) == owner &&
             Identity::OwnerScope(secret, "company", "anonymous", std::nullopt).empty(),
         "the owner scope is private to one owner of one plane and needs the secret");
  const auto owned = support.ApplyKnowledgeScope(nlohmann::json::object(), request, "user",
                                                 user_scope);
  Expect(owned.at("owner_scope") == user_scope && !owned.contains("scope_id") &&
             owned.at("include_graph").get<bool>(),
         "an owner without a company scope keeps the plane context policy");
  const auto owned_company = support.ApplyKnowledgeScope(
      {{"knowledge_scope_id", "casi.company.test.work"}}, request, "user", user_scope);
  Expect(owned_company.at("owner_scope") == user_scope &&
             owned_company.at("scope_id") == "casi.company.test.work" &&
             !owned_company.at("include_graph").get<bool>(),
         "an owner keeps the company scope and adds the owner scope");
  Expect(!support.ApplyKnowledgeScope(nlohmann::json::object(), request, owner, owner)
              .contains("owner_scope") &&
             !support.ApplyKnowledgeScope(nlohmann::json::object(), request, "anonymous",
                                          "external_subject:x")
                  .contains("owner_scope"),
         "only an owner: scope becomes the owner scope");

  // The chat path: the knowledge context request of a user names its owner
  // scope, admits it and counts it in the retrieval trace.
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-knowledge-context-request-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  naim::controller::PlaneInteractionResolution resolution;
  resolution.db_path = (root / "controller.sqlite").string();
  resolution.desired_state.plane_name = "company";
  resolution.desired_state.knowledge = naim::KnowledgeSettings{};
  resolution.desired_state.knowledge->enabled = true;
  naim::controller::InteractionRequestContext context;
  context.request_id = "request-1";
  context.owner_kind = "user";
  context.owner_user_id = 7;
  context.payload = {{"knowledge_scope_id", "casi.company.test.work"},
                     {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "q"}}})}};
  const auto chat = naim::controller::BuildKnowledgeContextRequest(resolution, context);
  const auto chat_scope =
      Identity::OwnerScope(Identity::Secret(resolution.db_path), "company", "user", 7);
  Expect(chat.body.at("owner_scope") == chat_scope &&
             chat.body.at("scope_id") == "casi.company.test.work" &&
             chat.protected_scopes == std::vector<std::string>{chat_scope} &&
             std::find(chat.trace.scope_ids.begin(), chat.trace.scope_ids.end(), chat_scope) !=
                 chat.trace.scope_ids.end(),
         "the chat knowledge request names, admits and traces the owner scope");
  context.owner_kind = "anonymous";
  context.owner_user_id.reset();
  const auto anonymous = naim::controller::BuildKnowledgeContextRequest(resolution, context);
  Expect(!anonymous.body.contains("owner_scope") && anonymous.protected_scopes.empty(),
         "an anonymous chat request admits no protected scope");
  context.owner_kind = owner;
  const auto subject = naim::controller::BuildKnowledgeContextRequest(resolution, context);
  Expect(subject.protected_scopes == std::vector<std::string>{owner},
         "a subject chat request admits its subject scope");
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  std::cout << "ok: interaction-owner-knowledge-scope\n";
  return 0;
}
