#include "naim/api/knowledge/knowledge_vault_http_service.h"

#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "naim/api/knowledge/knowledge_vault_http_reply.h"
#include "naim/api/knowledge/knowledge_vault_request_reader.h"

namespace naim::controller {
namespace {

constexpr std::string_view kPlanePrefix = "/api/v1/planes/";

}  // namespace

bool KnowledgeVaultHttpService::IsReadOnlyRequest(const HttpRequest& request) {
  if (request.method == "GET") {
    return true;
  }
  if (request.method != "POST") {
    return false;
  }
  const auto path = VaultPath(request.path);
  return path == "/api/v1/knowledge-vault/graph-activity" ||
         path == "/api/v1/knowledge-vault/graph-overview" ||
         path == "/api/v1/knowledge-vault/graph-neighborhood" ||
         path == "/api/v1/knowledge-vault/search" ||
         path == "/api/v1/knowledge-vault/context" ||
         path == "/api/v1/knowledge-vault/query-route";
}

bool KnowledgeVaultHttpService::IsOpenForUser(const HttpRequest& request) {
  if (IsReadOnlyRequest(request)) {
    return true;
  }
  if (request.method != "POST" || !IsPlanePath(request.path)) {
    return false;
  }
  return IsClientSync(VaultPath(request.path));
}

bool KnowledgeVaultHttpService::IsClientSync(std::string_view path) {
  return path == "/api/v1/knowledge-vault/client-sync/export" ||
         path == "/api/v1/knowledge-vault/client-sync/push";
}

bool KnowledgeVaultHttpService::IsRecordWrite(const std::string& method, std::string_view path) {
  constexpr std::string_view prefix = "/api/v1/knowledge-vault/";
  if (!path.starts_with(prefix)) {
    return false;
  }
  path.remove_prefix(prefix.size());
  if (method == "POST") {
    return path == "relations" || path == "blocks/purge-prefix" || path == "overlays" ||
           path == "markdown-import" || path.starts_with("replica-merges/");
  }
  return (method == "PUT" && path.starts_with("reviews/")) ||
         (method == "DELETE" && (path.starts_with("blocks/") || path.starts_with("relations/") ||
                                 path.starts_with("sources/")));
}

bool KnowledgeVaultHttpService::IsPlanePath(const std::string& path) {
  return path.starts_with(kPlanePrefix);
}

std::string KnowledgeVaultHttpService::VaultPath(const std::string& path) {
  if (!IsPlanePath(path)) {
    return path;
  }
  const auto end = path.find('/', kPlanePrefix.size());
  if (end == std::string::npos || end == kPlanePrefix.size()) {
    return {};
  }
  return "/api/v1" + path.substr(end);
}

void KnowledgeVaultHttpService::LimitToPlane(HttpRequest* request) {
  const auto path = VaultPath(request->path);
  if (!IsPlanePath(request->path) ||
      (!IsClientSync(path) && !IsRecordWrite(request->method, path))) {
    return;
  }
  SetLimit(request, "plane_only");
}

void KnowledgeVaultHttpService::ClosePrivateRecords(HttpRequest* request) {
  const auto path = VaultPath(request->path);
  const bool block_write = request->method == "POST" &&
                           (path == "/api/v1/knowledge-vault/blocks" ||
                            path == "/api/v1/knowledge-vault/blocks/purge-batch");
  if (block_write ||
      (request->method == "PUT" && path.starts_with("/api/v1/knowledge-vault/heads/"))) {
    SetLimit(request, "private_closed");
  }
}

void KnowledgeVaultHttpService::SetLimit(HttpRequest* request, const char* limit) {
  auto body = request->body.empty() ? nlohmann::json::object()
                                    : nlohmann::json::parse(request->body, nullptr, false);
  // The runtime refuses a body that is not an object.
  if (body.is_object()) {
    body[limit] = true;
    request->body = body.dump();
  }
}

namespace {

bool IsPlaneScopedKnowledgeRoute(const std::string& path) {
  constexpr const char* kPrefix = "/api/v1/knowledge-vault/";
  if (path.rfind(kPrefix, 0) != 0) {
    return false;
  }
  const std::string suffix = path.substr(std::string(kPrefix).size());
  return suffix == "graph-activity" ||
         suffix == "graph-overview" ||
         suffix == "search" ||
         suffix == "context" ||
         suffix == "query-route" ||
         suffix == "source-ingest" ||
         suffix == "log-segments" ||
         suffix == "graph-neighborhood" ||
         suffix == "overlays" ||
         suffix == "markdown-import" ||
         suffix == "blocks" ||
         suffix.rfind("blocks/", 0) == 0 ||
         suffix == "relations" ||
         suffix.rfind("relations/", 0) == 0 ||
         suffix == "sources" ||
         suffix.rfind("sources/", 0) == 0 ||
         suffix.rfind("replica-merges", 0) == 0 ||
         suffix.rfind("client-sync/", 0) == 0;
}

nlohmann::json SelectedKnowledgeIds(const naim::DesiredState& desired_state) {
  nlohmann::json selected = nlohmann::json::array();
  if (!desired_state.knowledge.has_value()) {
    return selected;
  }
  for (const auto& knowledge_id : desired_state.knowledge->selected_knowledge_ids) {
    if (!knowledge_id.empty()) {
      selected.push_back(knowledge_id);
    }
  }
  return selected;
}

bool MissingOrEmptyArray(const nlohmann::json& value, const char* key) {
  if (!value.contains(key)) {
    return true;
  }
  return value.at(key).is_array() && value.at(key).empty();
}

}  // namespace

namespace {

constexpr std::array<std::string_view, 2> kPrivateIdPrefixes{"skill-data-", "subject-memory-"};

bool PrivateId(std::string_view id) {
  return std::any_of(kPrivateIdPrefixes.begin(), kPrivateIdPrefixes.end(),
                     [&](std::string_view prefix) { return id.starts_with(prefix); });
}

// A purge prefix that can select a private id.
bool PrivatePrefix(std::string_view prefix) {
  return std::any_of(kPrivateIdPrefixes.begin(), kPrivateIdPrefixes.end(),
                     [&](std::string_view id) {
                       return id.starts_with(prefix) || prefix.starts_with(id);
                     });
}

bool NamesPrivateId(const nlohmann::json& body) {
  for (const auto* field : {"block_id", "knowledge_id", "from_block_id", "to_block_id",
                            "center_id"}) {
    const auto value = body.value(field, nlohmann::json());
    if (value.is_string() && PrivateId(value.get_ref<const std::string&>())) return true;
  }
  for (const auto* field : {"block_ids", "knowledge_ids", "center_ids"}) {
    const auto values = body.value(field, nlohmann::json::array());
    if (values.is_array() && std::any_of(values.begin(), values.end(), [](const auto& value) {
          return value.is_string() && PrivateId(value.template get_ref<const std::string&>());
        })) {
      return true;
    }
  }
  const auto prefix = body.value("block_id_prefix", nlohmann::json());
  return prefix.is_string() && PrivatePrefix(prefix.get_ref<const std::string&>());
}

}  // namespace

std::optional<HttpResponse> KnowledgeVaultHttpService::GuardProtectedKnowledge(
    HttpRequest* request) {
  const auto refuse = [](const std::string& message) {
    return KnowledgeVaultHttpReply::Payload(
        403, nlohmann::json{{"status", "forbidden"},
                            {"code", "protected_knowledge"},
                            {"message", message}});
  };
  const auto path = VaultPath(request->path);
  constexpr std::string_view prefix = "/api/v1/knowledge-vault/";
  if (path.starts_with(prefix)) {
    const auto suffix = path.substr(prefix.size());
    for (const std::string_view collection : {"blocks/", "heads/"}) {
      if (suffix.starts_with(collection) &&
          PrivateId(std::string_view(suffix).substr(collection.size()))) {
        return refuse("private owner data is not open through this route");
      }
    }
  }
  if (request->body.empty()) return std::nullopt;
  auto body = nlohmann::json::parse(request->body, nullptr, false);
  if (!body.is_object()) return std::nullopt;
  body.erase("owner_scope");
  if (!naim::knowledge::RequestProtectedScopes(body).empty()) {
    return refuse("protected scopes are not open through this route");
  }
  if (NamesPrivateId(body)) return refuse("private owner data is not open through this route");
  request->body = body.dump();
  return std::nullopt;
}

KnowledgeVaultHttpService::KnowledgeVaultHttpService(KnowledgeVaultService service)
    : service_(std::move(service)) {}

nlohmann::json KnowledgeVaultHttpService::ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return nlohmann::json::object();
  }
  const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
  if (parsed.is_discarded()) {
    throw std::runtime_error("request body is not valid JSON");
  }
  return parsed;
}

KnowledgeVaultCandidatesQuery KnowledgeVaultHttpService::CandidatesQuery(
    const HttpRequest& request) {
  KnowledgeVaultCandidatesQuery query;
  if (const auto selected = request.query_params.find("service_id");
      selected != request.query_params.end()) {
    query.service_id = selected->second;
  }
  if (const auto refresh = request.query_params.find("refresh");
      refresh != request.query_params.end()) {
    query.refresh = refresh->second == "true" || refresh->second == "1";
  }
  if (const auto checkpoint = request.query_params.find("checkpoint_sequence");
      checkpoint != request.query_params.end()) {
    query.checkpoint_sequence = checkpoint->second;
  }
  return query;
}

std::optional<HttpResponse> KnowledgeVaultHttpService::HandleRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  constexpr const char* kPrefix = "/api/v1/knowledge-vault";
  if (!StartsWith(request.path, kPrefix)) {
    return std::nullopt;
  }
  if (!HasExactForm(request.path)) {
    return RouteNotFound();
  }
  try {
    if (request.path == std::string(kPrefix) + "/status" && request.method == "GET") {
      const auto selected = request.query_params.find("service_id");
      const auto status = service_.BuildStatus(
          db_path, selected == request.query_params.end() ? "kv_default" : selected->second);
      return KnowledgeVaultHttpReply::Payload(
          status.value("status", "") == "not_found" ? 404 : 200, status);
    }
    if (request.path == std::string(kPrefix) + "/candidates" && request.method == "GET") {
      return KnowledgeVaultHttpReply::Of(
          service_.ListCandidates(db_path, CandidatesQuery(request)));
    }
    if (request.path == std::string(kPrefix) + "/elect" && request.method == "POST") {
      return KnowledgeVaultHttpReply::Of(service_.ElectService(db_path, ParseJsonBody(request)));
    }
    if (request.path == std::string(kPrefix) + "/apply" && request.method == "POST") {
      return KnowledgeVaultHttpReply::Of(service_.ApplyService(db_path, ParseJsonBody(request)));
    }
    if (request.path == std::string(kPrefix) + "/attach" && request.method == "POST") {
      return KnowledgeVaultHttpReply::Of(
          service_.AttachExternalService(db_path, ParseJsonBody(request)));
    }
    if (request.path == std::string(kPrefix) + "/stop" && request.method == "POST") {
      return KnowledgeVaultHttpReply::Of(service_.StopService(db_path, ParseJsonBody(request)));
    }
    const std::string suffix = StripPrefix(request.path, kPrefix);
    if (suffix.rfind("/blocks", 0) == 0 ||
        suffix.rfind("/heads", 0) == 0 ||
        suffix.rfind("/relations", 0) == 0 ||
        suffix.rfind("/search", 0) == 0 ||
        suffix.rfind("/context", 0) == 0 ||
        suffix.rfind("/query-route", 0) == 0 ||
        suffix.rfind("/source-ingest", 0) == 0 ||
        suffix.rfind("/log-segments", 0) == 0 ||
        suffix.rfind("/capsules", 0) == 0 ||
        suffix.rfind("/overlays", 0) == 0 ||
        suffix.rfind("/replica-merges", 0) == 0 ||
        suffix.rfind("/reviews", 0) == 0 ||
        suffix.rfind("/repair", 0) == 0 ||
        suffix.rfind("/cleanup", 0) == 0 ||
        suffix.rfind("/sources", 0) == 0 ||
        suffix.rfind("/jobs", 0) == 0 ||
        suffix.rfind("/markdown-export", 0) == 0 ||
        suffix.rfind("/markdown-import", 0) == 0 ||
        suffix.rfind("/client-sync", 0) == 0 ||
        suffix.rfind("/graph-activity", 0) == 0 ||
        suffix.rfind("/graph-overview", 0) == 0 ||
        suffix.rfind("/graph-neighborhood", 0) == 0 ||
        suffix.rfind("/catalog", 0) == 0) {
      return service_.ProxyServiceRequest(db_path, KnowledgeVaultRequestReader::From(request),
                                          "/v1" + suffix);
    }
    return RouteNotFound();
  } catch (const std::exception& error) {
    return KnowledgeVaultHttpReply::Payload(
        500,
        nlohmann::json{{"status", "internal_error"}, {"message", error.what()}});
  }
}

std::optional<HttpResponse> KnowledgeVaultHttpService::HandlePlaneRequest(
    const std::string& db_path,
    const HttpRequest& request,
    const naim::DesiredState& desired_state,
    const std::string& plane_name) const {
  const auto scoped = BuildPlaneScopedRequest(request, desired_state, plane_name);
  if (!IsOpenForPlane(scoped.method, scoped.path)) {
    return RouteNotFound();
  }
  return HandleRequest(db_path, scoped);
}

bool KnowledgeVaultHttpService::HasExactForm(std::string_view path) {
  const auto closed = std::string(path) + "/";
  return !closed.contains("//") && !closed.contains("/./") && !closed.contains("/../");
}

bool KnowledgeVaultHttpService::IsOpenForPlane(const std::string& method,
                                               std::string_view path) {
  static const std::set<std::string_view> data_routes{
      "blocks",          "capsules",       "catalog",        "client-sync",
      "context",         "graph-activity", "graph-overview", "graph-neighborhood",
      "heads",           "jobs",           "log-segments",   "markdown-export",
      "markdown-import", "overlays",       "query-route",    "relations",
      "replica-merges",  "reviews",        "search",         "source-ingest",
      "sources"};
  constexpr std::string_view prefix = "/api/v1/knowledge-vault/";
  if (!path.starts_with(prefix)) {
    return false;
  }
  path.remove_prefix(prefix.size());
  if (path == "status") {
    return method == "GET";
  }
  return data_routes.contains(path.substr(0, path.find('/')));
}

HttpResponse KnowledgeVaultHttpService::RouteNotFound() {
  return KnowledgeVaultHttpReply::Payload(
      404,
      nlohmann::json{{"status", "not_found"}, {"message", "knowledge vault route not found"}});
}

std::string KnowledgeVaultHttpService::PlaneServiceId(const naim::DesiredState& desired_state) {
  return desired_state.knowledge.has_value() && !desired_state.knowledge->service_id.empty()
             ? desired_state.knowledge->service_id
             : std::string("kv_default");
}

HttpRequest KnowledgeVaultHttpService::BuildPlaneScopedRequest(
    const HttpRequest& request,
    const naim::DesiredState& desired_state,
    const std::string& plane_name) {
  HttpRequest rewritten = request;
  const auto vault_path = VaultPath(request.path);
  if (!IsPlanePath(request.path) || vault_path.empty()) {
    return rewritten;
  }
  rewritten.path = vault_path;
  rewritten.query_params["service_id"] = PlaneServiceId(desired_state);
  if (rewritten.path == "/api/v1/knowledge-vault/replica-merges/status") {
    rewritten.query_params["plane_id"] = plane_name;
  }

  const bool scoped_method = request.method == "POST" || request.method == "DELETE";
  if (!IsRecordWrite(request.method, rewritten.path) &&
      (!scoped_method || !IsPlaneScopedKnowledgeRoute(rewritten.path))) {
    return rewritten;
  }

  nlohmann::json body = nlohmann::json::object();
  if (!request.body.empty()) {
    body = nlohmann::json::parse(request.body, nullptr, false);
    if (body.is_discarded() || !body.is_object()) {
      return rewritten;
    }
  }

  body["plane_id"] = plane_name;
  body["protected_plane"] = desired_state.protected_plane;
  const auto selected_ids = SelectedKnowledgeIds(desired_state);
  if (rewritten.path == "/api/v1/knowledge-vault/graph-activity" ||
      rewritten.path == "/api/v1/knowledge-vault/graph-overview" ||
      rewritten.path == "/api/v1/knowledge-vault/graph-neighborhood" ||
      IsClientSync(rewritten.path) || IsRecordWrite(request.method, rewritten.path)) {
    body["selected_knowledge_ids"] = selected_ids;
  }
  if (rewritten.path == "/api/v1/knowledge-vault/context" &&
      !selected_ids.empty() &&
      MissingOrEmptyArray(body, "selected_knowledge_ids")) {
    body["selected_knowledge_ids"] = selected_ids;
  }
  if (rewritten.path == "/api/v1/knowledge-vault/graph-neighborhood" &&
      !selected_ids.empty() &&
      MissingOrEmptyArray(body, "knowledge_ids")) {
    body["knowledge_ids"] = selected_ids;
  }
  rewritten.body = body.dump();
  rewritten.headers["Content-Type"] = "application/json";
  return rewritten;
}

bool KnowledgeVaultHttpService::StartsWith(
    const std::string& value,
    const std::string& prefix) {
  return value.rfind(prefix, 0) == 0;
}

std::string KnowledgeVaultHttpService::StripPrefix(
    const std::string& value,
    const std::string& prefix) {
  return value.substr(prefix.size());
}

}  // namespace naim::controller
