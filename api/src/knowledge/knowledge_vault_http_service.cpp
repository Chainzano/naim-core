#include "naim/api/knowledge/knowledge_vault_http_service.h"

#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "naim/api/http/route_actions.h"
#include "naim/api/knowledge/knowledge_vault_http_reply.h"
#include "naim/api/knowledge/knowledge_vault_request_reader.h"
#include "naim/http/http_message_support.h"
#include "naim/http/invalid_json_body.h"

namespace naim::controller {

namespace {

constexpr std::string_view kRoot = "/api/v1/knowledge-vault";

}  // namespace

bool KnowledgeVaultHttpService::IsReadOnlyRequest(const RoutedRequest& request) {
  if (request.http().method == "GET") {
    return true;
  }
  if (request.http().method != "POST") {
    return false;
  }
  const auto path = ServicePath(request);
  return path == "/graph-activity" || path == "/graph-overview" ||
         path == "/graph-neighborhood" || path == "/search" || path == "/context" ||
         path == "/query-route";
}

std::string KnowledgeVaultHttpService::ServicePath(const RoutedRequest& request) {
  return IsPlaneRequest(request) ? request.Argument("path")
                                 : request.http().path.substr(kRoot.size());
}

bool KnowledgeVaultHttpService::IsPlaneRequest(const RoutedRequest& request) {
  static const RouteActions<bool> plane{{"knowledge.plane.forward", true}};
  return plane.HasPath(request);
}

bool KnowledgeVaultHttpService::IsOpenForUser(const RoutedRequest& request) {
  return IsReadOnlyRequest(request) ||
         (request.http().method == "POST" && IsPlaneRequest(request) &&
          IsClientSync(ServicePath(request)));
}

bool KnowledgeVaultHttpService::IsClientSync(std::string_view path) {
  return path == "/client-sync/export" || path == "/client-sync/push";
}

bool KnowledgeVaultHttpService::IsRecordWrite(const std::string& method, std::string_view path) {
  if (!path.starts_with('/')) {
    return false;
  }
  path.remove_prefix(1);
  if (method == "POST") {
    return path == "relations" || path == "blocks/purge-prefix" || path == "overlays" ||
           path == "markdown-import" || path.starts_with("replica-merges/");
  }
  return (method == "PUT" && path.starts_with("reviews/")) ||
         (method == "DELETE" && (path.starts_with("blocks/") || path.starts_with("relations/") ||
                                 path.starts_with("sources/")));
}

void KnowledgeVaultHttpService::LimitToPlane(const RoutedRequest& routed, HttpRequest* request) {
  if (!IsPlaneRequest(routed)) {
    return;
  }
  const auto path = ServicePath(routed);
  if (!IsClientSync(path) && !IsRecordWrite(request->method, path)) {
    return;
  }
  SetLimit(request, "plane_only");
}

void KnowledgeVaultHttpService::ClosePrivateRecords(std::string_view service_path,
                                                    HttpRequest* request) {
  const bool block_write =
      request->method == "POST" &&
      (service_path == "/blocks" || service_path == "/blocks/purge-batch");
  if (block_write || (request->method == "PUT" && service_path.starts_with("/heads/"))) {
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

bool IsPlaneScopedKnowledgeRoute(const std::string& service_path) {
  if (!service_path.starts_with('/')) {
    return false;
  }
  const std::string suffix = service_path.substr(1);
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
    const std::string& service_path, HttpRequest* request) {
  const auto refuse = [](const std::string& message) {
    return KnowledgeVaultHttpReply::Payload(
        403, nlohmann::json{{"status", "forbidden"},
                            {"code", "protected_knowledge"},
                            {"message", message}});
  };
  for (const std::string_view collection : {"/blocks/", "/heads/"}) {
    if (service_path.starts_with(collection) &&
        PrivateId(std::string_view(service_path).substr(collection.size()))) {
      return refuse("private owner data is not open through this route");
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
    const RoutedRequest& routed) const {
  static const RouteActions<bool> forwarded{{"knowledge.forward", true}};
  static const RouteActions<Action> actions{
      {"knowledge.status", Action::kStatus},
      {"knowledge.candidates", Action::kCandidates},
      {"knowledge.elect", Action::kElect},
      {"knowledge.apply", Action::kApply},
      {"knowledge.attach", Action::kAttach},
      {"knowledge.stop", Action::kStop},
  };
  if (!forwarded.HasPath(routed)) {
    return std::nullopt;
  }
  const auto& request = routed.http();
  if (!HasExactForm(request.path)) {
    return RouteNotFound();
  }
  try {
    if (const auto* action = actions.Find(routed)) {
      return Control(*action, db_path, request);
    }
    const std::string suffix = ServicePath(routed);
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
  } catch (const InvalidJsonBody& error) {
    return KnowledgeVaultHttpReply::Payload(
        400,
        nlohmann::json{{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::exception& error) {
    return KnowledgeVaultHttpReply::Payload(
        500,
        nlohmann::json{{"status", "internal_error"}, {"message", error.what()}});
  }
}

HttpResponse KnowledgeVaultHttpService::Control(Action action,
                                                const std::string& db_path,
                                                const HttpRequest& request) const {
  switch (action) {
    case Action::kStatus: {
      const auto selected = request.query_params.find("service_id");
      const auto status = service_.BuildStatus(
          db_path, selected == request.query_params.end() ? "kv_default" : selected->second);
      return KnowledgeVaultHttpReply::Payload(
          status.value("status", "") == "not_found" ? 404 : 200, status);
    }
    case Action::kCandidates:
      return KnowledgeVaultHttpReply::Of(
          service_.ListCandidates(db_path, CandidatesQuery(request)));
    case Action::kElect:
      return KnowledgeVaultHttpReply::Of(
          service_.ElectService(db_path, HttpMessageSupport::ParseJsonBody(request)));
    case Action::kApply:
      return KnowledgeVaultHttpReply::Of(
          service_.ApplyService(db_path, HttpMessageSupport::ParseJsonBody(request)));
    case Action::kAttach:
      return KnowledgeVaultHttpReply::Of(
          service_.AttachExternalService(db_path, HttpMessageSupport::ParseJsonBody(request)));
    case Action::kStop:
      return KnowledgeVaultHttpReply::Of(
          service_.StopService(db_path, HttpMessageSupport::ParseJsonBody(request)));
  }
  throw std::logic_error("unknown Knowledge Vault action");
}

std::optional<HttpResponse> KnowledgeVaultHttpService::HandlePlaneRequest(
    const std::string& db_path,
    const RoutedRequest& request,
    const naim::DesiredState& desired_state,
    const std::string& plane_name) const {
  if (!IsOpenForPlane(request.http().method, ServicePath(request))) {
    return RouteNotFound();
  }
  const auto scoped = BuildPlaneScopedRequest(request, desired_state, plane_name);
  return HandleRequest(db_path, RoutedRequest(scoped));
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
  if (!path.starts_with('/')) {
    return false;
  }
  path.remove_prefix(1);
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
    const RoutedRequest& routed,
    const naim::DesiredState& desired_state,
    const std::string& plane_name) {
  const auto& request = routed.http();
  const auto service_path = ServicePath(routed);
  HttpRequest rewritten = request;
  rewritten.path = std::string(kRoot) + service_path;
  rewritten.query_params["service_id"] = PlaneServiceId(desired_state);
  if (service_path == "/replica-merges/status") {
    rewritten.query_params["plane_id"] = plane_name;
  }

  const bool scoped_method = request.method == "POST" || request.method == "DELETE";
  const bool record_write = IsRecordWrite(request.method, service_path);
  if (!record_write && (!scoped_method || !IsPlaneScopedKnowledgeRoute(service_path))) {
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
  if (service_path == "/graph-activity" ||
      service_path == "/graph-overview" ||
      service_path == "/graph-neighborhood" ||
      IsClientSync(service_path) || record_write) {
    body["selected_knowledge_ids"] = selected_ids;
  }
  if (service_path == "/context" &&
      !selected_ids.empty() &&
      MissingOrEmptyArray(body, "selected_knowledge_ids")) {
    body["selected_knowledge_ids"] = selected_ids;
  }
  if (service_path == "/graph-neighborhood" &&
      !selected_ids.empty() &&
      MissingOrEmptyArray(body, "knowledge_ids")) {
    body["knowledge_ids"] = selected_ids;
  }
  rewritten.body = body.dump();
  rewritten.headers["Content-Type"] = "application/json";
  return rewritten;
}

}  // namespace naim::controller
