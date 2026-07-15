#include "knowledge/knowledge_vault_service.h"

#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <thread>
#include <vector>

#include "app/controller_time_support.h"
#include "http/controller_http_server_support.h"
#include "knowledge/knowledge_vault_service_repository.h"
#include "model/model_library_node_placement.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {

constexpr int kHostdRuntimeProxyTimeoutMs = 120000;
constexpr int kKnowledgeVaultHostdFreshHeartbeatSeconds = 180;

struct HostdRouteStatus {
  bool available = false;
  nlohmann::json diagnostic = nlohmann::json::object();
};

bool HostSessionIsFresh(const naim::RegisteredHostRecord& host) {
  return ModelLibraryNodePlacement::HasFreshSession(
      ModelLibraryNodePlacement::BuildSummary(host),
      kKnowledgeVaultHostdFreshHeartbeatSeconds);
}

bool IsSelectedStorageNode(const ModelLibraryNodeSummary& summary) {
  return ModelLibraryNodePlacement::IsAvailableStorageCandidate(
      summary,
      kKnowledgeVaultHostdFreshHeartbeatSeconds);
}

std::string KnowledgeVaultPlaneName(const std::string& service_id) {
  return "knowledge-vault:" + service_id;
}

nlohmann::json SerializeApplyAssignment(const naim::HostAssignment& assignment) {
  return nlohmann::json{
      {"id", assignment.id},
      {"status", naim::ToString(assignment.status)},
      {"attempt_count", assignment.attempt_count},
      {"max_attempts", assignment.max_attempts},
      {"status_message", assignment.status_message},
  };
}

std::optional<naim::HostAssignment> LoadLatestApplyAssignment(
    const std::string& db_path,
    const KnowledgeVaultServiceRecord& record) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto assignments = store.LoadHostAssignments(
      record.node_name,
      std::nullopt,
      KnowledgeVaultPlaneName(record.service_id));
  for (auto it = assignments.rbegin(); it != assignments.rend(); ++it) {
    if (it->assignment_type == "knowledge-vault-apply") {
      return *it;
    }
  }
  return std::nullopt;
}

bool RuntimeProbeShouldWaitForApply(
    const std::string& db_path,
    const KnowledgeVaultServiceRecord& record,
    nlohmann::json& status) {
  const auto apply_assignment = LoadLatestApplyAssignment(db_path, record);
  if (!apply_assignment.has_value() ||
      apply_assignment->status == naim::HostAssignmentStatus::Applied) {
    return false;
  }

  status["apply_assignment"] = SerializeApplyAssignment(*apply_assignment);
  if (apply_assignment->status == naim::HostAssignmentStatus::Failed) {
    status["status"] = "failed";
    status["runtime_error"] = apply_assignment->status_message;
  }
  return true;
}

int SupersedePendingKnowledgeVaultProxyAssignments(
    naim::ControllerStore& store,
    const KnowledgeVaultServiceRecord& record,
    const std::string& reason) {
  const std::string plane_prefix =
      "runtime-http-proxy:knowledge-vault:" + record.service_id + ":";
  int updated = 0;
  for (const auto& assignment :
       store.LoadHostAssignments(record.node_name, std::nullopt, std::nullopt)) {
    if (assignment.assignment_type != "runtime-http-proxy" ||
        assignment.plane_name.rfind(plane_prefix, 0) != 0 ||
        (assignment.status != naim::HostAssignmentStatus::Pending &&
         assignment.status != naim::HostAssignmentStatus::Claimed)) {
      continue;
    }
    store.UpdateHostAssignmentStatus(
        assignment.id,
        naim::HostAssignmentStatus::Superseded,
        reason);
    ++updated;
  }
  return updated;
}

HostdRouteStatus EvaluateHostdRoute(
    naim::ControllerStore& store,
    const KnowledgeVaultServiceRecord& record) {
  HostdRouteStatus result;
  result.diagnostic = nlohmann::json{
      {"status", "error"},
      {"code", "knowledge_vault_hostd_unavailable"},
      {"message", "knowledge vault storage hostd is unavailable or stale"},
      {"service_id", record.service_id},
      {"node_name", record.node_name},
      {"fresh_heartbeat_seconds", kKnowledgeVaultHostdFreshHeartbeatSeconds},
  };

  if (record.node_name.empty()) {
    result.diagnostic["code"] = "knowledge_vault_proxy_route_missing";
    result.diagnostic["message"] = "knowledge vault loopback endpoint has no node binding";
    return result;
  }

  const auto host = store.LoadRegisteredHost(record.node_name);
  if (!host.has_value()) {
    result.diagnostic["reason"] = "registered host record is missing";
    return result;
  }

  const auto heartbeat_age =
      ControllerTimeSupport::HeartbeatAgeSeconds(host->last_heartbeat_at);
  result.diagnostic["registration_state"] = host->registration_state;
  result.diagnostic["session_state"] = host->session_state;
  result.diagnostic["session_expires_at"] =
      host->session_expires_at.empty() ? nlohmann::json(nullptr)
                                       : nlohmann::json(host->session_expires_at);
  result.diagnostic["last_heartbeat_at"] =
      host->last_heartbeat_at.empty() ? nlohmann::json(nullptr)
                                      : nlohmann::json(host->last_heartbeat_at);
  result.diagnostic["heartbeat_age_seconds"] =
      heartbeat_age.has_value() ? nlohmann::json(*heartbeat_age) : nlohmann::json(nullptr);

  if (!HostSessionIsFresh(*host)) {
    return result;
  }

  result.available = true;
  result.diagnostic = nlohmann::json{
      {"status", "ok"},
      {"node_name", record.node_name},
      {"last_heartbeat_at", host->last_heartbeat_at},
      {"session_expires_at", host->session_expires_at},
      {"heartbeat_age_seconds", heartbeat_age.value_or(0)},
  };
  return result;
}

bool CachedStatusIsUsable(const KnowledgeVaultServiceRecord& record) {
  return record.status == "ready" && !record.schema_version.empty();
}

std::string NormalizeEndpointHost(std::string value) {
  if (value.rfind("http://", 0) == 0) {
    value = value.substr(7);
  }
  const auto slash = value.find('/');
  if (slash != std::string::npos) {
    value = value.substr(0, slash);
  }
  const auto colon = value.rfind(':');
  if (colon != std::string::npos) {
    value = value.substr(0, colon);
  }
  return value;
}

bool IsLoopbackEndpointHost(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

nlohmann::json BuildHeaderArray(const std::map<std::string, std::string>& headers) {
  nlohmann::json result = nlohmann::json::array();
  for (const auto& [key, value] : headers) {
    result.push_back(nlohmann::json::array({key, value}));
  }
  return result;
}

HttpResponse ParseHostdProxyResponsePayload(const nlohmann::json& progress) {
  if (!progress.is_object() || !progress.contains("response") ||
      !progress.at("response").is_object()) {
    return KnowledgeVaultService::BuildJsonResponse(
        502,
        nlohmann::json{
            {"status", "error"},
            {"code", "knowledge_vault_proxy_response_missing"},
            {"message", "hostd knowledge vault proxy did not return an upstream response"}});
  }
  const auto& response_payload = progress.at("response");
  HttpResponse response;
  response.status_code = response_payload.value("status_code", 502);
  response.content_type =
      response_payload.value("content_type", std::string("application/json"));
  response.body = response_payload.value("body", std::string{});
  if (response_payload.contains("headers") &&
      response_payload.at("headers").is_object()) {
    for (const auto& [key, value] : response_payload.at("headers").items()) {
      if (value.is_string()) {
        response.headers[key] = value.get<std::string>();
      }
    }
  }
  if (!response.content_type.empty()) {
    response.headers["Content-Type"] = response.content_type;
  }
  return response;
}

void RefreshCachedStatusFromMutationResponse(
    const std::string& db_path,
    const KnowledgeVaultServiceRecord& record,
    const std::string& method,
    const HttpResponse& response) {
  if (response.status_code < 200 || response.status_code >= 300) {
    return;
  }
  if (method != "POST" && method != "PUT") {
    return;
  }
  if (response.body.empty()) {
    return;
  }
  const auto payload = nlohmann::json::parse(response.body, nullptr, false);
  if (payload.is_discarded() || !payload.is_object()) {
    return;
  }
  const int event_sequence = payload.value("event_sequence", 0);
  if (event_sequence <= 0 || event_sequence < record.latest_event_sequence) {
    return;
  }
  KnowledgeVaultServiceRepository{}.UpdateServiceStatus(
      db_path,
      record.service_id,
      nlohmann::json{
          {"status", "ready"},
          {"schema_version",
           record.schema_version.empty() ? std::string("knowledge.v1") : record.schema_version},
          {"index_epoch", "idx_" + std::to_string(event_sequence)},
          {"latest_event_sequence", event_sequence},
      });
}

}  // namespace

nlohmann::json KnowledgeVaultService::BuildStatus(const std::string& db_path) const {
  const KnowledgeVaultServiceRepository repository;
  const auto record = repository.LoadService(db_path, "kv_default");
  if (!record.has_value()) {
    return nlohmann::json{
        {"service_id", "kv_default"},
        {"status", "stopped"},
        {"managed_by", "naim-controller"},
        {"runtime_entity", "separate-container"},
    };
  }

  nlohmann::json status{
      {"service_id", record->service_id},
      {"status", record->status},
      {"status_message", record->status_message},
      {"node_name", record->node_name},
      {"image", record->image},
      {"endpoint", "http://" + record->endpoint_host + ":" + std::to_string(record->endpoint_port)},
      {"transport", IsLoopbackEndpointHost(record->endpoint_host)
                        ? "hostd-runtime-proxy"
                        : "direct-http"},
      {"schema_version", record->schema_version.empty() ? nlohmann::json(nullptr) : nlohmann::json(record->schema_version)},
      {"index_epoch", record->index_epoch.empty() ? nlohmann::json(nullptr) : nlohmann::json(record->index_epoch)},
      {"latest_event_sequence", record->latest_event_sequence},
      {"managed_by", "naim-controller"},
      {"runtime_entity", "separate-container"},
  };

  if (IsLoopbackEndpointHost(record->endpoint_host)) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto route = EvaluateHostdRoute(store, *record);
    status["hostd_route"] = route.diagnostic;
    if (!route.available) {
      const int superseded = SupersedePendingKnowledgeVaultProxyAssignments(
          store,
          *record,
          "superseded because knowledge vault hostd route is unavailable");
      status["status"] = "unavailable";
      status["runtime_error"] = route.diagnostic.value("message", std::string{});
      status["superseded_proxy_assignments"] = superseded;
      return status;
    }
  }

  if (RuntimeProbeShouldWaitForApply(db_path, *record, status)) {
    return status;
  }
  if (CachedStatusIsUsable(*record)) {
    return status;
  }

  try {
    const auto live =
        IsLoopbackEndpointHost(record->endpoint_host)
            ? SendHostdRuntimeProxy(
                  db_path,
                  *record,
                  "GET",
                  "/v1/status",
                  "",
                  {},
                  kHostdRuntimeProxyTimeoutMs)
            : SendDirectRuntime(*record, "GET", "/v1/status", "", {});
    if (live.status_code >= 200 && live.status_code < 300) {
      const auto payload = nlohmann::json::parse(live.body, nullptr, false);
      if (!payload.is_discarded() && payload.is_object()) {
        repository.UpdateServiceStatus(db_path, record->service_id, payload);
        status["runtime"] = payload;
        status["status"] = payload.value("status", std::string("ready"));
      }
    }
  } catch (const std::exception& error) {
    status["runtime_error"] = error.what();
  }
  return status;
}

nlohmann::json KnowledgeVaultService::EnsureServiceForDesiredState(
    const std::string& db_path,
    const naim::DesiredState& desired_state,
    const std::string& source_label) const {
  if (!desired_state.knowledge.has_value() || !desired_state.knowledge->enabled) {
    return nlohmann::json{
        {"status", "skipped"},
        {"reason", "desired state does not enable Knowledge Vault"},
        {"plane_name", desired_state.plane_name},
    };
  }

  const std::string service_id =
      desired_state.knowledge->service_id.empty()
          ? std::string("kv_default")
          : desired_state.knowledge->service_id;
  const auto existing =
      KnowledgeVaultServiceRepository{}.LoadService(db_path, service_id);
  if (existing.has_value()) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto host = store.LoadRegisteredHost(existing->node_name);
    if (host.has_value() &&
        IsSelectedStorageNode(ModelLibraryNodePlacement::BuildSummary(*host))) {
      return nlohmann::json{
          {"status", "exists"},
          {"service_id", service_id},
          {"node_name", existing->node_name},
          {"image", existing->image},
          {"source", source_label},
      };
    }
  }

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.headers["Content-Type"] = "application/json";
  nlohmann::json apply_body{{"service_id", service_id}};
  if (existing.has_value()) {
    apply_body["image"] = existing->image;
    apply_body["endpoint_host"] = existing->endpoint_host;
    apply_body["port"] = existing->endpoint_port;
  }
  request.body = apply_body.dump();
  HttpResponse response;
  try {
    response = ApplyService(db_path, request);
  } catch (const std::exception& error) {
    return nlohmann::json{
        {"status", "unavailable"},
        {"reason", error.what()},
        {"service_id", service_id},
        {"source", source_label},
        {"plane_name", desired_state.plane_name},
    };
  }
  auto payload = nlohmann::json::parse(response.body, nullptr, false);
  if (payload.is_discarded() || !payload.is_object()) {
    payload = nlohmann::json::object();
  }
  payload["source"] = source_label;
  payload["plane_name"] = desired_state.plane_name;
  payload["ensure_status_code"] = response.status_code;
  if (existing.has_value() &&
      payload.value("node_name", std::string{}) != existing->node_name) {
    payload["failover"] = true;
    payload["previous_node_name"] = existing->node_name;
  }
  return payload;
}

HttpResponse KnowledgeVaultService::ApplyService(
    const std::string& db_path,
    const HttpRequest& request) const {
  const auto body = ParseJsonBody(request);
  KnowledgeVaultServiceRecord record;
  record.service_id = body.value("service_id", std::string("kv_default"));
  KnowledgeVaultServiceRepository repository;
  const auto previous = repository.LoadService(db_path, record.service_id);
  record.node_name = SelectStorageNode(db_path, body);
  const std::string storage_root = LoadStorageRoot(db_path, record.node_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto selected_host = store.LoadRegisteredHost(record.node_name);
  const auto selected_summary =
      selected_host.has_value()
          ? ModelLibraryNodePlacement::BuildSummary(*selected_host)
          : ModelLibraryNodeSummary{};
  record.image = body.value("image", DefaultKnowledgeImage());
  record.endpoint_host = body.value(
      "endpoint_host",
      std::string("127.0.0.1"));
  record.endpoint_host = NormalizeEndpointHost(record.endpoint_host);
  record.endpoint_port = body.value("port", 18200);
  record.status = "starting";
  record.desired_state_json = nlohmann::json{
      {"service_id", record.service_id},
      {"node_name", record.node_name},
      {"image", record.image},
      {"endpoint_host", record.endpoint_host},
      {"endpoint_port", record.endpoint_port},
      {"storage_root", storage_root},
      {"placement_role", selected_summary.derived_role},
      {"storage_fallback",
       selected_summary.derived_role == "worker" &&
           !selected_summary.storage_role_enabled},
  }.dump();
  repository.UpsertService(db_path, record);

  naim::HostAssignment assignment;
  assignment.node_name = record.node_name;
  assignment.plane_name = KnowledgeVaultPlaneName(record.service_id);
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = "knowledge-vault-apply";
  assignment.desired_state_json = record.desired_state_json;
  assignment.artifacts_root = "";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "apply knowledge vault service";

  const std::string plane_name = KnowledgeVaultPlaneName(record.service_id);
  store.SupersedeHostAssignmentsForPlane(
      plane_name,
      "superseded by knowledge vault placement update");
  std::vector<naim::HostAssignment> assignments;
  if (previous.has_value() && previous->node_name != record.node_name) {
    naim::HostAssignment stop_previous;
    stop_previous.node_name = previous->node_name;
    stop_previous.plane_name = plane_name;
    stop_previous.desired_generation = 0;
    stop_previous.max_attempts = 3;
    stop_previous.assignment_type = "knowledge-vault-stop";
    stop_previous.desired_state_json = previous->desired_state_json;
    stop_previous.artifacts_root = "";
    stop_previous.status = naim::HostAssignmentStatus::Pending;
    stop_previous.status_message =
        "stop previous knowledge vault placement after storage failover";
    assignments.push_back(std::move(stop_previous));
  }
  assignments.push_back(std::move(assignment));
  store.EnqueueHostAssignments(
      assignments,
      "superseded by knowledge vault apply");
  return BuildJsonResponse(
      202,
      nlohmann::json{
          {"service_id", record.service_id},
          {"status", "queued"},
          {"node_name", record.node_name},
          {"image", record.image},
          {"placement_role", selected_summary.derived_role},
          {"storage_fallback",
           selected_summary.derived_role == "worker" &&
               !selected_summary.storage_role_enabled},
      });
}

HttpResponse KnowledgeVaultService::StopService(
    const std::string& db_path,
    const HttpRequest& request) const {
  const auto body = ParseJsonBody(request);
  const std::string service_id = body.value("service_id", std::string("kv_default"));
  const auto record = KnowledgeVaultServiceRepository{}.LoadService(db_path, service_id);
  if (!record.has_value()) {
    return BuildJsonResponse(
        404,
        nlohmann::json{{"status", "not_found"}, {"message", "knowledge vault service not found"}});
  }

  naim::HostAssignment assignment;
  assignment.node_name = record->node_name;
  assignment.plane_name = KnowledgeVaultPlaneName(record->service_id);
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = "knowledge-vault-stop";
  assignment.desired_state_json = record->desired_state_json;
  assignment.artifacts_root = "";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "stop knowledge vault service";

  naim::ControllerStore store(db_path);
  store.Initialize();
  store.EnqueueHostAssignments({assignment}, "superseded by knowledge vault stop");
  return BuildJsonResponse(
      202,
      nlohmann::json{{"service_id", service_id}, {"status", "queued"}, {"node_name", record->node_name}});
}

HttpResponse KnowledgeVaultService::ProxyServiceRequest(
    const std::string& db_path,
    const HttpRequest& request,
    const std::string& upstream_path,
    int timeout_ms) const {
  const int effective_timeout_ms =
      timeout_ms > 0 ? timeout_ms : kHostdRuntimeProxyTimeoutMs;
  auto service_id = std::string("kv_default");
  if (const auto selected = request.query_params.find("service_id");
      selected != request.query_params.end() && !selected->second.empty()) {
    service_id = selected->second;
  }
  const auto record = KnowledgeVaultServiceRepository{}.LoadService(db_path, service_id);
  if (!record.has_value()) {
    return BuildJsonResponse(
        404,
        nlohmann::json{{"status", "not_found"},
                       {"service_id", service_id},
                       {"message", "knowledge vault service not configured"}});
  }
  std::map<std::string, std::string> headers;
  const std::string content_type = HeaderValue(request, "Content-Type");
  if (!content_type.empty()) {
    headers["Content-Type"] = content_type;
  }
  std::string path = upstream_path;
  bool first_query_param = true;
  for (const auto& [key, value] : request.query_params) {
    if (key == "service_id") {
      continue;
    }
    path += first_query_param ? "?" : "&";
    first_query_param = false;
    path += ControllerHttpServerSupport::UrlEncode(key);
    path += "=";
    path += ControllerHttpServerSupport::UrlEncode(value);
  }
  if (IsLoopbackEndpointHost(record->endpoint_host)) {
    auto response = SendHostdRuntimeProxy(
        db_path,
        *record,
        request.method,
        path,
        request.body,
        headers,
        effective_timeout_ms);
    RefreshCachedStatusFromMutationResponse(db_path, *record, request.method, response);
    return response;
  }
  auto response = SendDirectRuntime(*record, request.method, path, request.body, headers);
  RefreshCachedStatusFromMutationResponse(db_path, *record, request.method, response);
  return response;
}

HttpResponse KnowledgeVaultService::BuildJsonResponse(
    int status_code,
    const nlohmann::json& payload) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump();
  response.headers["Cache-Control"] = "no-store";
  return response;
}

nlohmann::json KnowledgeVaultService::ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return nlohmann::json::object();
  }
  const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
  if (parsed.is_discarded()) {
    throw std::runtime_error("request body is not valid JSON");
  }
  return parsed;
}

std::string KnowledgeVaultService::DefaultKnowledgeImage() {
  const char* image = std::getenv("NAIM_KNOWLEDGE_IMAGE");
  return image != nullptr && *image != '\0'
             ? std::string(image)
             : std::string("registry.example.org/naim/knowledge-runtime:latest");
}

std::string KnowledgeVaultService::HeaderValue(
    const HttpRequest& request,
    const std::string& key) {
  const auto it = request.headers.find(key);
  return it == request.headers.end() ? std::string{} : it->second;
}

std::string KnowledgeVaultService::SelectStorageNode(
    const std::string& db_path,
    const nlohmann::json& request) const {
  const std::string requested = request.value("node_name", std::string{});
  naim::ControllerStore store(db_path);
  store.Initialize();
  std::vector<ModelLibraryNodeSummary> candidates;
  for (const auto& host : store.LoadRegisteredHosts()) {
    const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (!IsSelectedStorageNode(summary)) {
      continue;
    }
    if (!requested.empty() && requested == summary.node_name) {
      return requested;
    }
    candidates.push_back(summary);
  }
  if (!requested.empty()) {
    throw std::runtime_error(
        "requested knowledge storage node is not connected or selected for storage");
  }
  const auto selected = ModelLibraryNodePlacement::SelectPreferredStorageNode(
      std::move(candidates),
      kKnowledgeVaultHostdFreshHeartbeatSeconds);
  if (selected.has_value()) {
    return selected->node_name;
  }
  throw std::runtime_error(
      "no connected Storage or Worker node is available for Knowledge Vault");
}

std::string KnowledgeVaultService::LoadStorageRoot(
    const std::string& db_path,
    const std::string& node_name) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  for (const auto& host : store.LoadRegisteredHosts()) {
    const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (summary.node_name == node_name) {
      return summary.storage_root;
    }
  }
  return {};
}

HttpResponse KnowledgeVaultService::SendDirectRuntime(
    const KnowledgeVaultServiceRecord& record,
    const std::string& method,
    const std::string& upstream_path,
    const std::string& body,
    const std::map<std::string, std::string>& headers) const {
  std::vector<std::pair<std::string, std::string>> header_pairs;
  for (const auto& [key, value] : headers) {
    header_pairs.emplace_back(key, value);
  }
  return SendControllerHttpRequest(
      ParseControllerEndpointTarget(
          record.endpoint_host + ":" + std::to_string(record.endpoint_port)),
      method,
      upstream_path,
      body,
      header_pairs);
}

HttpResponse KnowledgeVaultService::SendHostdRuntimeProxy(
    const std::string& db_path,
    const KnowledgeVaultServiceRecord& record,
    const std::string& method,
    const std::string& upstream_path,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    int timeout_ms) const {
  if (record.node_name.empty()) {
    return BuildJsonResponse(
        502,
        nlohmann::json{
            {"status", "error"},
            {"code", "knowledge_vault_proxy_route_missing"},
            {"message", "knowledge vault loopback endpoint has no node binding"}});
  }
  const std::string request_id =
      "kv-" + record.service_id + "-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  const std::string proxy_plane_name =
      "runtime-http-proxy:knowledge-vault:" + record.service_id + ":" + request_id;

  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto route = EvaluateHostdRoute(store, record);
  if (!route.available) {
    const int superseded = SupersedePendingKnowledgeVaultProxyAssignments(
        store,
        record,
        "superseded because knowledge vault hostd route is unavailable");
    auto payload = route.diagnostic;
    payload["superseded_proxy_assignments"] = superseded;
    return BuildJsonResponse(503, payload);
  }

  naim::HostAssignment assignment;
  assignment.node_name = record.node_name;
  assignment.plane_name = proxy_plane_name;
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = "runtime-http-proxy";
  assignment.desired_state_json =
      nlohmann::json{
          {"target_host", record.endpoint_host},
          {"target_port", record.endpoint_port},
          {"method", method},
          {"path", upstream_path},
          {"body", body},
          {"headers", BuildHeaderArray(headers)},
          {"request_id", request_id},
          {"policy", "knowledge-vault"},
      }
          .dump();
  assignment.artifacts_root = "";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "proxy knowledge vault HTTP request";
  store.EnqueueHostAssignments({assignment}, "superseded knowledge vault proxy request");

  const auto assignments = store.LoadHostAssignments(
      record.node_name,
      std::nullopt,
      proxy_plane_name);
  if (assignments.empty()) {
    return BuildJsonResponse(
        500,
        nlohmann::json{
            {"status", "error"},
            {"code", "knowledge_vault_proxy_queue_failed"},
            {"message", "failed to queue hostd knowledge vault proxy assignment"}});
  }
  const int assignment_id = assignments.back().id;
  const auto started_at = std::chrono::steady_clock::now();
  while (std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - started_at)
             .count() < timeout_ms) {
    const auto current = store.LoadHostAssignment(assignment_id);
    if (!current.has_value()) {
      return BuildJsonResponse(
          500,
          nlohmann::json{
              {"status", "error"},
              {"code", "knowledge_vault_proxy_assignment_missing"},
              {"message", "hostd knowledge vault proxy assignment disappeared"}});
    }
    if (current->status == naim::HostAssignmentStatus::Applied) {
      const auto progress =
          nlohmann::json::parse(current->progress_json, nullptr, false);
      const auto response = ParseHostdProxyResponsePayload(progress);
      store.CompactCompletedProxyAssignmentPayload(assignment_id);
      return response;
    }
    if (current->status == naim::HostAssignmentStatus::Failed) {
      store.CompactCompletedProxyAssignmentPayload(assignment_id);
      return BuildJsonResponse(
          502,
          nlohmann::json{
              {"status", "error"},
              {"code", "knowledge_vault_proxy_failed"},
              {"message", current->status_message.empty()
                              ? "hostd knowledge vault proxy request failed"
                              : current->status_message}});
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return BuildJsonResponse(
      504,
      nlohmann::json{
          {"status", "error"},
          {"code", "knowledge_vault_proxy_timeout"},
          {"message", "timed out waiting for hostd knowledge vault proxy response"}});
}

HttpResponse KnowledgeVaultService::RecalculationUsageIndexs(const std::string &db_path) const {
  const KnowledgeVaultServiceRepository repository;

  const auto record = repository.LoadService(db_path, "kv_default");
  if (!record.has_value()) {
    return BuildJsonResponse(
      500,
      nlohmann::json{
                     {"status", "error"},
                     {"code", "knowledge_vault_not_available"},
                     {"message", "the knowledge service is not available"}});
  }

  std::string error_msg;
  try {
    return IsLoopbackEndpointHost(record->endpoint_host)
             ? SendHostdRuntimeProxy(db_path, *record, "POST", "/v1/recalcUsageIdeces", "", {},
                                     kHostdRuntimeProxyTimeoutMs)
             : SendDirectRuntime(*record, "POST", "/v1/recalcUsageIdeces", {}, {});

  } catch (const std::exception& error) {

    return BuildJsonResponse(
      500,
      nlohmann::json{
                     {"status", "error"},
                     {"code", "knowledge_vault_not_available"},
                     {"message", "the knowledge service is not available"}});

    error_msg = error.what();
  }

  return BuildJsonResponse(
    500,
    nlohmann::json{
                   {"status", "error"},
                   {"code", "runtime_error"},
                   {"message", error_msg}});
}

HttpResponse KnowledgeVaultService::CleanUnusageData(const std::string &db_path) const {
  const KnowledgeVaultServiceRepository repository;

  const auto record = repository.LoadService(db_path, "kv_default");
  if (!record.has_value()) {
    return BuildJsonResponse(
      500,
      nlohmann::json{
                     {"status", "error"},
                     {"code", "knowledge_vault_not_available"},
                     {"message", "the knowledge service is not available"}});
  }

  std::string error_msg;
  try {
    return IsLoopbackEndpointHost(record->endpoint_host)
             ? SendHostdRuntimeProxy(db_path, *record, "POST", "/v1/cleanUnusageData", "", {},
                                     kHostdRuntimeProxyTimeoutMs)
    : SendDirectRuntime(*record, "POST", "/v1/cleanUnusageData", {}, {});

  } catch (const std::exception& error) {

    return BuildJsonResponse(
      500,
      nlohmann::json{
                     {"status", "error"},
                     {"code", "knowledge_vault_not_available"},
                     {"message", "the knowledge service is not available"}});

    error_msg = error.what();
  }

  return BuildJsonResponse(
    500,
    nlohmann::json{
                   {"status", "error"},
                   {"code", "runtime_error"},
                   {"message", error_msg}});
}

}  // namespace naim::controller
