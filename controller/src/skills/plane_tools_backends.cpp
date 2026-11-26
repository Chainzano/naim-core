#include "skills/plane_tools_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>
#include <utility>

#include "app/controller_time_support.h"
#include "browsing/plane_browsing_service.h"
#include "interaction/interaction_request_payload_support.h"
#include "knowledge/knowledge_vault_service.h"
#include "naim/core/runtime_http_policy.h"
#include "skills/plane_skill_runner_client.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr int kMaxSearchResults = 20;
constexpr std::size_t kMaxFetchTextBytes = 256 * 1024;

json Receipt(const std::string& op, const std::string& target, const std::string& status,
             std::size_t bytes) {
  return json{{"op", op},
              {"target", target},
              {"status", status},
              {"bytes", bytes},
              {"at", ControllerTimeSupport::UtcNowSqlTimestamp()}};
}

std::string KnowledgeServiceId(const naim::DesiredState& state) {
  const auto service_id = state.knowledge ? state.knowledge->service_id : std::string{};
  return service_id.empty() ? "kv_default" : service_id;
}

bool IsBlockId(const std::string& value) {
  return !value.empty() && value.size() <= 200 &&
         value.find_first_not_of('.') != std::string::npos &&
         std::all_of(value.begin(), value.end(), [](unsigned char ch) {
           return std::isalnum(ch) != 0 || ch == '-' || ch == '_' || ch == '.' || ch == ':';
         });
}

// The Knowledge Vault scope fields of a request body, with the same rules as
// the interaction knowledge context.
json ApplyScope(const PlaneToolsScope& scope, json body) {
  json payload = json::object();
  if (!scope.knowledge_scope_id.empty()) payload["knowledge_scope_id"] = scope.knowledge_scope_id;
  try {
    return InteractionRequestPayloadSupport{}.ApplyKnowledgeScope(payload, std::move(body),
                                                                  scope.owner_kind);
  } catch (const std::invalid_argument&) {
    throw PlaneCtxError("invalid_knowledge_scope", json(nullptr));
  }
}

// The scopes of a request body: scope_ids, or the one scope_id.
std::vector<std::string> RequestedScopes(const json& body) {
  std::vector<std::string> scopes;
  for (const auto& scope : body.value("scope_ids", json::array())) {
    if (scope.is_string()) scopes.push_back(scope.get<std::string>());
  }
  if (body.value("scope_id", json()).is_string()) {
    scopes.push_back(body.at("scope_id").get<std::string>());
  }
  return scopes;
}

// The scope rule of the Knowledge Vault search: a subject block only for its
// subject, and a scoped block only for a request of one of its scopes.
bool ScopeAllowed(const json& block_scopes, const std::vector<std::string>& requested) {
  const auto has = [&](const std::string& scope) {
    return std::find(requested.begin(), requested.end(), scope) != requested.end();
  };
  if (!block_scopes.is_array() || block_scopes.empty()) return true;
  for (const auto& scope : block_scopes) {
    if (scope.is_string() && scope.get<std::string>().starts_with("external_subject:") &&
        !has(scope.get<std::string>())) {
      return false;
    }
  }
  if (requested.empty()) return true;
  return std::any_of(block_scopes.begin(), block_scopes.end(), [&](const json& scope) {
    return scope.is_string() && has(scope.get<std::string>());
  });
}

HttpResponse SendKnowledge(const PlaneToolsScope& scope, const std::string& method,
                           const std::string& path, const json& body, int timeout_ms) {
  HttpRequest request;
  request.method = method;
  request.headers["Content-Type"] = "application/json";
  request.query_params["service_id"] = KnowledgeServiceId(scope.desired_state);
  if (!body.is_null()) request.body = body.dump();
  return KnowledgeVaultService().ProxyServiceRequest(scope.db_path, request, path, timeout_ms);
}

PlaneCtxReply KnowledgeSearch(const PlaneToolsScope& scope, const std::string& op,
                              const json& args, int timeout_ms) {
  const auto query = args.value("query", json()).is_string() ? args.at("query").get<std::string>()
                                                             : std::string{};
  if (query.empty() || query.size() > 4096) {
    throw PlaneCtxError("invalid_query", Receipt(op, "", "error", 0));
  }
  const auto limit = args.value("limit", json(10));
  const auto body = ApplyScope(
      scope, json{{"plane_id", scope.desired_state.plane_name},
                  {"query", query},
                  {"limit", std::clamp(limit.is_number_integer() ? limit.get<int>() : 10, 1,
                                       kMaxSearchResults)},
                  {"selected_knowledge_ids", scope.selected_knowledge_ids}});
  const auto target = KnowledgeServiceId(scope.desired_state);
  const auto response = SendKnowledge(scope, "POST", "/v1/search", body, timeout_ms);
  const auto parsed = json::parse(response.body, nullptr, false);
  if (response.status_code != 200 || !parsed.is_object() ||
      !parsed.value("results", json(nullptr)).is_array()) {
    throw PlaneCtxError("knowledge_unavailable",
                        Receipt(op, target, "error", response.body.size()));
  }
  json results = json::array();
  for (const auto& item : parsed.at("results")) {
    if (!item.is_object() || item.value("mode", std::string{}) == "redacted") continue;
    results.push_back(json{{"blockId", item.value("block_id", std::string{})},
                           {"knowledgeId", item.value("knowledge_id", std::string{})},
                           {"title", item.value("title", std::string{})},
                           {"summary", item.value("summary", std::string{})},
                           {"score", item.value("score", 0.0)}});
  }
  return PlaneCtxReply{std::move(results), Receipt(op, target, "ok", response.body.size())};
}

PlaneCtxReply KnowledgeRead(const PlaneToolsScope& scope, const std::string& op,
                            const json& args, int timeout_ms) {
  const auto block_id = args.value("blockId", json()).is_string()
                            ? args.at("blockId").get<std::string>()
                            : std::string{};
  if (!IsBlockId(block_id)) throw PlaneCtxError("invalid_block_id", Receipt(op, "", "error", 0));
  const auto response = SendKnowledge(scope, "GET", "/v1/blocks/" + block_id, nullptr, timeout_ms);
  const auto parsed = json::parse(response.body, nullptr, false);
  const auto block = parsed.is_object() ? parsed.value("block", json(nullptr)) : json(nullptr);
  const auto receipt_status = [&](const std::string& status) {
    return Receipt(op, block_id, status, response.body.size());
  };
  if (response.status_code != 200 || !block.is_object() ||
      parsed.value("status", std::string{}) == "deleted") {
    throw PlaneCtxError("not_found", receipt_status("error"));
  }
  // The block must be in the knowledge of the plane: the selected knowledge
  // when the plane selects it, else a block that the plane owns.
  const auto knowledge_id = block.value("knowledge_id", std::string{});
  const auto& selected = scope.selected_knowledge_ids;
  const bool in_plane =
      selected.empty()
          ? block.value("owner_plane_id", std::string{}) == scope.desired_state.plane_name
          : std::find(selected.begin(), selected.end(), knowledge_id) != selected.end();
  const auto requested = RequestedScopes(ApplyScope(scope, json::object()));
  if (!in_plane || !ScopeAllowed(block.value("scope_ids", json::array()), requested)) {
    throw PlaneCtxError("not_found", receipt_status("error"));
  }
  return PlaneCtxReply{json{{"blockId", block_id},
                            {"knowledgeId", knowledge_id},
                            {"versionId", block.value("version_id", std::string{})},
                            {"title", block.value("title", std::string{})},
                            {"type", block.value("type", std::string{})},
                            {"body", block.value("body", std::string{})}},
                       receipt_status("ok")};
}

PlaneCtxReply HttpGet(const PlaneToolsScope& scope, const std::string& op, const json& args,
                      int timeout_ms) {
  const auto url = args.value("url", json()).is_string() ? args.at("url").get<std::string>()
                                                         : std::string{};
  if (url.empty() || url.size() > 4096) throw PlaneCtxError("invalid_url", Receipt(op, "", "error", 0));
  const PlaneBrowsingService browsing;
  if (!browsing.IsEnabled(scope.desired_state)) {
    throw PlaneCtxError("not_supported", Receipt(op, url, "error", 0));
  }
  // The rest of the call time, within the WebGateway response limit.
  const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
                         naim::core::WebGatewayResponseTimeout("POST"))
                         .count();
  std::string error_code;
  std::string error_message;
  const auto response = browsing.ProxyPlaneBrowsingRequest(
      scope.db_path, scope.desired_state, "POST", "/fetch", json{{"url", url}}.dump(),
      &error_code, &error_message,
      static_cast<int>(std::min<long long>(timeout_ms, limit)));
  if (!response) {
    throw PlaneCtxError(error_code.empty() ? "fetch_failed" : error_code,
                        Receipt(op, url, "error", 0));
  }
  const auto parsed = json::parse(response->body, nullptr, false);
  if (response->status_code != 200 || !parsed.is_object()) {
    const auto code = parsed.is_object() && parsed.value("error", json()).is_string()
                          ? parsed.at("error").get<std::string>()
                          : std::string{};
    throw PlaneCtxError(code.empty() ? "fetch_failed" : code,
                        Receipt(op, url, "error", response->body.size()));
  }
  const auto text = parsed.value("visible_text", json()).is_string()
                        ? parsed.at("visible_text").get<std::string>()
                        : std::string{};
  return PlaneCtxReply{json{{"url", parsed.value("url", json(url))},
                            {"finalUrl", parsed.value("final_url", json(url))},
                            {"contentType", parsed.value("content_type", json(""))},
                            {"title", parsed.value("title", json(nullptr))},
                            {"text", TruncateUtf8(text, kMaxFetchTextBytes)},
                            {"truncated", text.size() > kMaxFetchTextBytes}},
                       Receipt(op, url, "ok", response->body.size())};
}

PlaneCtxReply RunControllerOperation(const PlaneToolsScope& scope, const std::string& op,
                                     const json& args, int timeout_ms) {
  if (!args.is_object()) throw PlaneCtxError("invalid_arguments", Receipt(op, "", "error", 0));
  if (op == "http.get") return HttpGet(scope, op, args, timeout_ms);
  const bool knowledge = scope.desired_state.knowledge && scope.desired_state.knowledge->enabled;
  if (knowledge && op == "knowledge.search") return KnowledgeSearch(scope, op, args, timeout_ms);
  if (knowledge && op == "knowledge.read") return KnowledgeRead(scope, op, args, timeout_ms);
  throw PlaneCtxError("not_supported", Receipt(op, "", "error", 0));
}

PlaneToolsRunnerReply RunInPlaneRunner(const std::string& db_path, const std::string& plane,
                                       const json& request, int timeout_ms) {
  auto response = RunPlaneSkill(db_path, plane, request, timeout_ms);
  return PlaneToolsRunnerReply{response.status_code, std::move(response.body)};
}

}  // namespace

PlaneToolsBackends DefaultPlaneToolsBackends() {
  return PlaneToolsBackends{RunInPlaneRunner, RunControllerOperation, nullptr};
}

}  // namespace naim::controller
