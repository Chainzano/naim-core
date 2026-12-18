#include "naim/control/knowledge/knowledge_vault_service.h"

#include "naim/security/operator_service_token_reader.h"

#include "naim/knowledge/client_sync_access_codec.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <ranges>
#include <stdexcept>
#include <thread>
#include <set>
#include <vector>

#include "naim/control/infra/controller_time_support.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/control/infra/controller_local_node.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/control/model/model_library_node_placement.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {

constexpr int kHostdRuntimeProxyTimeoutMs = 120000;
constexpr int kKnowledgeVaultHostdFreshHeartbeatSeconds = 180;
constexpr int kKnowledgeVaultStatusCacheSeconds = 30;
std::mutex knowledge_placement_mutex;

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
      kKnowledgeVaultHostdFreshHeartbeatSeconds) &&
      (summary.derived_role == "storage" || summary.storage_role_enabled);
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
  if (record.status != "ready" || record.schema_version.empty()) {
    return false;
  }
  const auto age = ControllerTimeSupport::TimestampAgeSeconds(record.updated_at);
  if (!age.has_value() || *age < 0 || *age > kKnowledgeVaultStatusCacheSeconds) {
    return false;
  }
  return record.latest_event_sequence <= 0 ||
         (!record.lineage_id.empty() && !record.head_event_hash.empty());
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

bool IsPrivateIpv4EndpointHost(const std::string& host) {
  int first = 0;
  int second = 0;
  int third = 0;
  int fourth = 0;
  int consumed = 0;
  if (std::sscanf(host.c_str(), "%d.%d.%d.%d%n", &first, &second, &third,
                  &fourth, &consumed) != 4 ||
      consumed != static_cast<int>(host.size()) ||
      !std::ranges::all_of(host, [](unsigned char character) {
        return (character >= '0' && character <= '9') || character == '.';
      })) {
    return false;
  }
  if (second < 0 || second > 255 || third < 0 || third > 255 ||
      fourth < 1 || fourth > 254) {
    return false;
  }
  return first == 10 || (first == 172 && second >= 16 && second <= 31) ||
         (first == 192 && second == 168);
}

bool IsControllerLocalRuntime(const KnowledgeVaultServiceRecord& record) {
  return IsLoopbackEndpointHost(record.endpoint_host) &&
         IsControllerLocalNodeName(record.node_name);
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
  const auto event_sequence = payload.value(
      "event_sequence", naim::knowledge::KnowledgeSequence{0});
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
      },
      record.placement_generation);
}

}  // namespace

nlohmann::json KnowledgeVaultService::BuildStatus(
    const std::string& db_path, const std::string& service_id) const {
  const KnowledgeVaultServiceRepository repository;
  const auto record = repository.LoadService(db_path, service_id);
  if (!record.has_value()) {
    return nlohmann::json{
        {"service_id", service_id},
        {"status", service_id == "kv_default" ? "stopped" : "not_found"},
        {"managed_by", "naim-controller"},
        {"runtime_entity", "separate-container"},
    };
  }

  const auto desired = nlohmann::json::parse(record->desired_state_json, nullptr, false);
  const bool read_only = desired.is_object() && desired.value("read_only", false);
  const auto additional_endpoint_hosts =
      desired.is_object() && desired.contains("additional_endpoint_hosts") &&
              desired.at("additional_endpoint_hosts").is_array()
          ? desired.at("additional_endpoint_hosts")
          : nlohmann::json::array();

  nlohmann::json status{
      {"service_id", record->service_id},
      {"status", record->status},
      {"read_only", read_only},
      {"additional_endpoint_hosts", additional_endpoint_hosts},
      {"status_message", record->status_message},
      {"node_name", record->node_name},
      {"image", record->image},
      {"endpoint", "http://" + record->endpoint_host + ":" + std::to_string(record->endpoint_port)},
      {"transport", IsControllerLocalRuntime(*record)
                        ? "direct-loopback"
                        : (IsLoopbackEndpointHost(record->endpoint_host)
                             ? "hostd-runtime-proxy"
                             : "direct-http")},
      {"schema_version", record->schema_version.empty() ? nlohmann::json(nullptr) : nlohmann::json(record->schema_version)},
      {"index_epoch", record->index_epoch.empty() ? nlohmann::json(nullptr) : nlohmann::json(record->index_epoch)},
      {"latest_event_sequence", record->latest_event_sequence},
      {"lineage_id", record->lineage_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(record->lineage_id)},
      {"head_event_hash", record->head_event_hash.empty() ? nlohmann::json(nullptr) : nlohmann::json(record->head_event_hash)},
      {"placement_generation", record->placement_generation},
      {"status_checked_at", record->updated_at.empty() ? nlohmann::json(nullptr)
                                                        : nlohmann::json(record->updated_at)},
      {"status_cache_ttl_seconds", kKnowledgeVaultStatusCacheSeconds},
      {"managed_by", "naim-controller"},
      {"runtime_entity", "separate-container"},
  };

  if (IsLoopbackEndpointHost(record->endpoint_host) &&
      !IsControllerLocalRuntime(*record)) {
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
        IsControllerLocalRuntime(*record)
            ? SendDirectRuntime(*record, "GET", "/v1/status", "", {})
            : IsLoopbackEndpointHost(record->endpoint_host)
            ? SendHostdRuntimeProxy(
                  db_path,
                  *record,
                  "GET",
                  "/v1/status",
                  "",
                  {},
                  kHostdRuntimeProxyTimeoutMs)
            : SendDirectRuntime(*record, "GET", "/v1/status", "", {});
    if (live.status_code < 200 || live.status_code >= 300)
      throw std::runtime_error("knowledge vault status probe returned HTTP " +
                               std::to_string(live.status_code));
    const auto payload = nlohmann::json::parse(live.body, nullptr, false);
    if (payload.is_discarded() || !payload.is_object())
      throw std::runtime_error("knowledge vault status probe returned invalid JSON");
    if (!repository.UpdateServiceStatus(
            db_path, record->service_id, payload, record->placement_generation)) {
      status["status"] = "placement_changed";
      status["runtime_error"] = "Knowledge Vault placement changed during probe";
      return status;
    }
    status["runtime"] = payload;
    status["status"] = payload.value("status", std::string("ready"));
  } catch (const std::exception& error) {
    if (!repository.MarkServiceUnavailable(
            db_path, record->service_id, error.what(), record->placement_generation)) {
      status["status"] = "placement_changed";
      status["runtime_error"] = "Knowledge Vault placement changed during probe";
      return status;
    }
    status["status"] = "unavailable";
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
    const auto live_status = service_id == "kv_default" ? BuildStatus(db_path)
                                                        : nlohmann::json::object();
    const bool verified_ready = service_id != "kv_default" ||
                                live_status.value("status", std::string{}) == "ready";
    const bool apply_in_progress = service_id == "kv_default" &&
                                   live_status.contains("apply_assignment") &&
                                   live_status.value("status", std::string{}) != "failed";
    const auto existing_desired = nlohmann::json::parse(
        existing->desired_state_json, nullptr, false);
    if (existing_desired.is_object() &&
        existing_desired.value("placement_mode", std::string{}) == "external" &&
        verified_ready) {
      return nlohmann::json{
          {"status", "exists"},
          {"service_id", service_id},
          {"node_name", existing->node_name},
          {"endpoint", "http://" + existing->endpoint_host + ":" +
                           std::to_string(existing->endpoint_port)},
          {"placement_mode", "external"},
          {"source", source_label},
      };
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto host = store.LoadRegisteredHost(existing->node_name);
    if ((verified_ready || apply_in_progress) && host.has_value() &&
        IsSelectedStorageNode(ModelLibraryNodePlacement::BuildSummary(*host))) {
      return nlohmann::json{
          {"status", "exists"},
          {"service_id", service_id},
          {"node_name", existing->node_name},
          {"image", existing->image},
          {"source", source_label},
      };
    }
    // A service record identifies the durable owner, not a disposable runtime.
    // A failed probe or stale heartbeat cannot prove that another node has its data.
    return nlohmann::json{
        {"status", "unavailable"},
        {"reason", "existing Knowledge Vault owner is not ready; explicit recovery is required"},
        {"service_id", service_id},
        {"node_name", existing->node_name},
        {"placement_generation", existing->placement_generation},
        {"source", source_label},
        {"plane_name", desired_state.plane_name},
    };
  }

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.headers["Content-Type"] = "application/json";
  nlohmann::json apply_body{{"service_id", service_id}};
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
  return payload;
}

HttpResponse KnowledgeVaultService::ApplyService(
    const std::string& db_path,
    const HttpRequest& request) const {
  std::lock_guard placement_lock(knowledge_placement_mutex);
  const auto body = ParseJsonBody(request);
  KnowledgeVaultServiceRecord record;
  record.service_id = body.value("service_id", std::string("kv_default"));
  KnowledgeVaultServiceRepository repository;
  const auto previous = repository.LoadService(db_path, record.service_id);
  bool previous_read_only = false;
  if (previous.has_value()) {
    const auto previous_state = nlohmann::json::parse(previous->desired_state_json, nullptr, false);
    previous_read_only = previous_state.is_object() &&
                         previous_state.value("read_only", false);
  }
  const bool read_only = body.value("read_only", previous_read_only);
  if (read_only && record.service_id == "kv_default") {
    return BuildJsonResponse(400, nlohmann::json{{"error", "invalid_archive_service_id"},
                                                  {"message", "the default knowledge vault cannot be read-only"}});
  }
  if (previous_read_only && !read_only) {
    return BuildJsonResponse(409, nlohmann::json{{"error", "archive_is_read_only"},
                                                  {"message", "an archive service cannot become writable"}});
  }
  if (previous.has_value() && body.contains("expected_placement_generation") &&
      body.value("expected_placement_generation", -1) != previous->placement_generation) {
    return BuildJsonResponse(
        409,
        nlohmann::json{{"status", "placement_changed"},
                       {"message", "Knowledge Vault placement generation must match"},
                       {"placement_generation", previous->placement_generation}});
  }
  auto placement = body;
  if (previous.has_value() && placement.value("node_name", std::string{}).empty()) {
    placement["node_name"] = previous->node_name;
  }
  record.node_name = SelectStorageNode(db_path, placement);
  if (previous.has_value() && record.node_name != previous->node_name) {
    return BuildJsonResponse(
        409,
        nlohmann::json{{"status", "migration_required"},
                       {"message", "Knowledge Vault relocation requires a verified migration"},
                       {"node_name", previous->node_name},
                       {"placement_generation", previous->placement_generation}});
  }
  const std::string storage_root = LoadStorageRoot(db_path, record.node_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto selected_host = store.LoadRegisteredHost(record.node_name);
  const auto selected_summary =
      selected_host.has_value()
          ? ModelLibraryNodePlacement::BuildSummary(*selected_host)
          : ModelLibraryNodeSummary{};
  record.image = body.value(
      "image", previous.has_value() ? previous->image : DefaultKnowledgeImage());
  record.endpoint_host = body.value(
      "endpoint_host",
      previous.has_value() ? previous->endpoint_host : std::string("127.0.0.1"));
  record.endpoint_host = NormalizeEndpointHost(record.endpoint_host);
  record.endpoint_port = body.value(
      "port", previous.has_value() ? previous->endpoint_port : 18200);
  std::vector<std::string> additional_endpoint_hosts;
  if (body.contains("additional_endpoint_hosts")) {
    if (!body.at("additional_endpoint_hosts").is_array()) {
      return BuildJsonResponse(400, nlohmann::json{{"error", "invalid_endpoint_hosts"}});
    }
    for (const auto& host : body.at("additional_endpoint_hosts")) {
      if (!host.is_string()) {
        return BuildJsonResponse(400, nlohmann::json{{"error", "invalid_endpoint_hosts"}});
      }
    }
    additional_endpoint_hosts =
        body.at("additional_endpoint_hosts").get<std::vector<std::string>>();
  } else if (previous.has_value()) {
    const auto previous_state = nlohmann::json::parse(previous->desired_state_json, nullptr, false);
    if (previous_state.is_object()) {
      additional_endpoint_hosts = previous_state.value(
          "additional_endpoint_hosts", std::vector<std::string>{});
    }
  }
  if (additional_endpoint_hosts.size() > 4) {
    return BuildJsonResponse(400, nlohmann::json{{"error", "too_many_endpoint_hosts"}});
  }
  std::set<std::string> unique_endpoint_hosts;
  for (const auto& host : additional_endpoint_hosts) {
    if (!IsPrivateIpv4EndpointHost(host) || host == record.endpoint_host ||
        NormalizeEndpointHost(host) != host || !unique_endpoint_hosts.insert(host).second) {
      return BuildJsonResponse(400, nlohmann::json{{"error", "invalid_endpoint_hosts"}});
    }
  }
  if (read_only &&
      (record.endpoint_host != "127.0.0.1" || !additional_endpoint_hosts.empty())) {
    return BuildJsonResponse(
        400, nlohmann::json{{"error", "archive_must_use_loopback"},
                             {"message", "a read-only archive must use only local loopback"}});
  }
  record.status = "starting";
  record.lineage_id = body.value("lineage_id", previous.has_value() ? previous->lineage_id : std::string{});
  record.head_event_hash = body.value("head_event_hash", previous.has_value() ? previous->head_event_hash : std::string{});
  record.latest_event_sequence = body.value(
      "latest_event_sequence", previous.has_value() ? previous->latest_event_sequence
                                                     : naim::knowledge::KnowledgeSequence{0});
  record.placement_generation = previous.has_value() ? previous->placement_generation + 1 : 1;
  record.desired_state_json = nlohmann::json{
      {"service_id", record.service_id},
      {"node_name", record.node_name},
      {"image", record.image},
      {"endpoint_host", record.endpoint_host},
      {"endpoint_port", record.endpoint_port},
      {"additional_endpoint_hosts", additional_endpoint_hosts},
      {"read_only", read_only},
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
  bool previous_was_external = false;
  if (previous.has_value()) {
    const auto previous_desired = nlohmann::json::parse(
        previous->desired_state_json, nullptr, false);
    previous_was_external = previous_desired.is_object() &&
        previous_desired.value("placement_mode", std::string{}) == "external";
  }
  if (previous.has_value() && !previous_was_external &&
      previous->node_name != record.node_name) {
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
          {"placement_generation", record.placement_generation},
      });
}

HttpResponse KnowledgeVaultService::AttachExternalService(
    const std::string& db_path,
    const HttpRequest& request) const {
  std::lock_guard placement_lock(knowledge_placement_mutex);
  const auto body = ParseJsonBody(request);
  KnowledgeVaultServiceRecord record;
  record.service_id = body.value("service_id", std::string("kv_default"));
  const auto existing = KnowledgeVaultServiceRepository{}.LoadService(
      db_path, record.service_id);
  if (existing.has_value()) {
    const auto state = nlohmann::json::parse(
        existing->desired_state_json, nullptr, false);
    if (state.is_object() && state.value("read_only", false)) {
      return BuildJsonResponse(
          409, nlohmann::json{{"error", "archive_is_read_only"},
                               {"message", "an archive service cannot become writable"}});
    }
  }
  record.endpoint_host = NormalizeEndpointHost(
      body.value("endpoint_host", std::string{}));
  record.endpoint_port = body.value("port", 18200);
  if (record.endpoint_host.empty() || IsLoopbackEndpointHost(record.endpoint_host)) {
    return BuildJsonResponse(
        400,
        nlohmann::json{{"status", "invalid_endpoint"},
                       {"message", "external Knowledge Vault endpoint must be non-loopback"}});
  }
  if (record.endpoint_port < 1 || record.endpoint_port > 65535) {
    return BuildJsonResponse(
        400,
        nlohmann::json{{"status", "invalid_endpoint"},
                       {"message", "external Knowledge Vault port is invalid"}});
  }
  record.node_name = body.value("selected_node", std::string("external"));
  record.image = body.value("image", DefaultKnowledgeImage());
  record.lineage_id = body.value("lineage_id", std::string{});
  record.head_event_hash = body.value("head_event_hash", std::string{});
  record.latest_event_sequence = body.value(
      "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
  record.status = "ready";
  record.schema_version = body.value("schema_version", std::string("knowledge.v1"));

  HttpResponse live;
  try {
    live = SendDirectRuntime(record, "GET", "/v1/status", "", {});
  } catch (const std::exception& error) {
    return BuildJsonResponse(
        502,
        nlohmann::json{{"status", "unreachable"}, {"message", error.what()}});
  }
  const auto runtime = nlohmann::json::parse(live.body, nullptr, false);
  if (live.status_code < 200 || live.status_code >= 300 || !runtime.is_object() ||
      runtime.value("status", std::string{}) != "ready") {
    return BuildJsonResponse(
        502,
        nlohmann::json{{"status", "unreachable"},
                       {"message", "external Knowledge Vault readiness probe failed"}});
  }
  const auto live_lineage = runtime.value("lineage_id", std::string{});
  const auto live_head = runtime.value("head_event_hash", std::string{});
  const auto live_sequence = runtime.value(
      "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
  if ((!record.lineage_id.empty() && record.lineage_id != live_lineage) ||
      (!record.head_event_hash.empty() && record.head_event_hash != live_head) ||
      record.latest_event_sequence != live_sequence) {
    return BuildJsonResponse(
        409,
        nlohmann::json{{"status", "candidate_changed"},
                       {"message", "external Knowledge Vault head changed after election"},
                       {"runtime", runtime}});
  }
  record.lineage_id = live_lineage;
  record.head_event_hash = live_head;
  record.latest_event_sequence = live_sequence;
  record.index_epoch = runtime.value("index_epoch", std::string{});
  record.schema_version = runtime.value("schema_version", record.schema_version);

  KnowledgeVaultServiceRepository repository;
  const auto previous = repository.LoadService(db_path, record.service_id);
  record.placement_generation = previous.has_value()
      ? previous->placement_generation + 1
      : 1;
  record.desired_state_json = nlohmann::json{
      {"service_id", record.service_id},
      {"placement_mode", "external"},
      {"owner_controller", body.value("owner_controller", std::string{})},
      {"selected_node", record.node_name},
      {"endpoint_host", record.endpoint_host},
      {"endpoint_port", record.endpoint_port},
  }.dump();

  if (previous.has_value()) {
    const auto previous_desired = nlohmann::json::parse(
        previous->desired_state_json, nullptr, false);
    if (!previous_desired.is_object() ||
        previous_desired.value("placement_mode", std::string{}) != "external") {
      naim::ControllerStore store(db_path);
      store.Initialize();
      naim::HostAssignment stop;
      stop.node_name = previous->node_name;
      stop.plane_name = KnowledgeVaultPlaneName(previous->service_id);
      stop.max_attempts = 3;
      stop.assignment_type = "knowledge-vault-stop";
      stop.desired_state_json = previous->desired_state_json;
      stop.status = naim::HostAssignmentStatus::Pending;
      stop.status_message = "stop local Knowledge Vault after federation attachment";
      store.EnqueueHostAssignments({stop}, "superseded by external Knowledge Vault attachment");
    }
  }
  repository.UpsertService(db_path, record);
  return BuildJsonResponse(
      200,
      nlohmann::json{{"service_id", record.service_id},
                     {"status", "ready"},
                     {"placement_mode", "external"},
                     {"selected_node", record.node_name},
                     {"endpoint", "http://" + record.endpoint_host + ":" +
                                      std::to_string(record.endpoint_port)},
                     {"lineage_id", record.lineage_id},
                     {"head_event_hash", record.head_event_hash},
                     {"latest_event_sequence", record.latest_event_sequence},
                     {"placement_generation", record.placement_generation}});
}

HttpResponse KnowledgeVaultService::ListCandidates(
    const std::string& db_path,
    const HttpRequest& request) const {
  const auto selected = request.query_params.find("service_id");
  const std::string service_id =
      selected == request.query_params.end() || selected->second.empty()
          ? std::string("kv_default")
          : selected->second;
  const auto refresh = request.query_params.find("refresh");
  std::optional<naim::knowledge::KnowledgeSequence> checkpoint_sequence;
  if (const auto checkpoint = request.query_params.find("checkpoint_sequence");
      checkpoint != request.query_params.end() && !checkpoint->second.empty()) {
    try {
      checkpoint_sequence = std::stoll(checkpoint->second);
    } catch (...) {
      return BuildJsonResponse(
          400, nlohmann::json{{"status", "invalid_checkpoint_sequence"}});
    }
    if (*checkpoint_sequence < 0) {
      return BuildJsonResponse(
          400, nlohmann::json{{"status", "invalid_checkpoint_sequence"}});
    }
  }
  const auto candidates = refresh != request.query_params.end() &&
                                  (refresh->second == "true" || refresh->second == "1")
      ? RefreshCandidates(db_path, service_id, DefaultKnowledgeImage(), checkpoint_sequence)
      : KnowledgeVaultServiceRepository{}.LoadCandidates(db_path, service_id);
  return BuildJsonResponse(
      200,
      nlohmann::json{{"service_id", service_id}, {"candidates", candidates}});
}

std::vector<nlohmann::json> KnowledgeVaultService::RefreshCandidates(
    const std::string& db_path,
    const std::string& service_id,
    const std::string& image,
    const std::optional<naim::knowledge::KnowledgeSequence>& checkpoint_sequence) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  KnowledgeVaultServiceRepository repository;
  std::vector<std::pair<int, std::string>> pending;
  std::set<std::string> eligible_nodes;
  std::map<std::string, std::string> eligible_endpoints;
  const auto existing_service = repository.LoadService(db_path, service_id);
  const int endpoint_port = existing_service.has_value()
      ? existing_service->endpoint_port
      : 18200;
  const auto enqueue_inspection = [&](const std::string& node_name,
                                      const std::optional<naim::knowledge::KnowledgeSequence>& checkpoint) {
    naim::HostAssignment assignment;
    assignment.node_name = node_name;
    assignment.plane_name =
        "knowledge-vault-inspect:" + service_id + ":" + node_name + ":" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    assignment.assignment_type = "knowledge-vault-inspect";
    nlohmann::json payload{{"service_id", service_id},
                           {"image", image},
                           {"endpoint_port", endpoint_port}};
    if (checkpoint.has_value()) {
      payload["checkpoint_sequences"] = nlohmann::json::array({*checkpoint});
    }
    assignment.desired_state_json = payload.dump();
    assignment.status = naim::HostAssignmentStatus::Pending;
    assignment.max_attempts = 2;
    assignment.status_message = "inspect knowledge vault candidate";
    store.EnqueueHostAssignments({assignment}, "superseded knowledge vault inspection");
    const auto queued = store.LoadHostAssignments(
        node_name, std::nullopt, assignment.plane_name);
    if (!queued.empty()) pending.emplace_back(queued.back().id, node_name);
  };

  for (const auto& host : store.LoadRegisteredHosts()) {
    const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (IsSelectedStorageNode(summary)) {
      eligible_nodes.insert(summary.node_name);
      auto endpoint_host = NormalizeEndpointHost(host.advertised_address);
      if (existing_service.has_value() && existing_service->node_name == summary.node_name &&
          !existing_service->endpoint_host.empty() &&
          !IsLoopbackEndpointHost(existing_service->endpoint_host)) {
        endpoint_host = existing_service->endpoint_host;
      }
      eligible_endpoints[summary.node_name] = std::move(endpoint_host);
      enqueue_inspection(summary.node_name, std::nullopt);
    }
  }
  const auto wait_for_inspections = [&] {
    const auto started = std::chrono::steady_clock::now();
    while (!pending.empty() &&
           std::chrono::steady_clock::now() - started < std::chrono::seconds(120)) {
      for (auto it = pending.begin(); it != pending.end();) {
        const auto current = store.LoadHostAssignment(it->first);
        if (!current.has_value() ||
            (current->status != naim::HostAssignmentStatus::Applied &&
             current->status != naim::HostAssignmentStatus::Failed)) {
          ++it;
          continue;
        }
        nlohmann::json candidate{{"node_name", it->second}, {"status", "failed"}};
        if (current->status == naim::HostAssignmentStatus::Applied) {
          const auto progress = nlohmann::json::parse(current->progress_json, nullptr, false);
          if (progress.is_object() && progress.value("candidate", nlohmann::json::object()).is_object()) {
            candidate = progress.at("candidate");
          }
        } else {
          candidate["message"] = current->status_message;
        }
        const auto old = repository.LoadCandidates(db_path, service_id);
        const auto previous = std::ranges::find_if(old, [&](const auto& value) {
          return value.value("node_name", std::string{}) == it->second;
        });
        if (previous != old.end() && previous->contains("checkpoint_hashes") &&
            candidate.contains("checkpoint_hashes")) {
          auto hashes = previous->at("checkpoint_hashes");
          hashes.update(candidate.at("checkpoint_hashes"));
          candidate["checkpoint_hashes"] = std::move(hashes);
        }
        repository.UpsertCandidate(db_path, service_id, it->second, candidate);
        it = pending.erase(it);
      }
      if (!pending.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    for (const auto& [_, node_name] : pending) {
      repository.UpsertCandidate(
          db_path, service_id, node_name,
          nlohmann::json{{"node_name", node_name},
                         {"status", "failed"},
                         {"message", "knowledge vault inspection timed out"}});
    }
    pending.clear();
  };
  wait_for_inspections();

  if (checkpoint_sequence.has_value() && *checkpoint_sequence > 0) {
    for (const auto& node_name : eligible_nodes) {
      enqueue_inspection(node_name, checkpoint_sequence);
    }
    wait_for_inspections();
  }

  auto candidates = repository.LoadCandidates(db_path, service_id);
  candidates.erase(
      std::remove_if(candidates.begin(), candidates.end(), [&](const auto& candidate) {
        return !eligible_nodes.contains(candidate.value("node_name", std::string{}));
      }),
      candidates.end());
  for (auto& candidate : candidates) {
    candidate["endpoint_host"] =
        eligible_endpoints[candidate.value("node_name", std::string{})];
    candidate["endpoint_port"] = endpoint_port;
  }
  auto ready = candidates;
  ready.erase(std::remove_if(ready.begin(), ready.end(), [](const auto& candidate) {
    return candidate.value("status", std::string{}) != "ready";
  }), ready.end());
  if (ready.size() > 1) {
    const auto newest = std::ranges::max_element(ready, {}, [](const auto& value) {
      return value.value("latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
    });
    std::set<naim::knowledge::KnowledgeSequence> checkpoints;
    for (const auto& candidate : ready) {
      const auto sequence = candidate.value(
          "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
      if (sequence > 0 && sequence < newest->value(
            "latest_event_sequence", naim::knowledge::KnowledgeSequence{0})) {
        checkpoints.insert(sequence);
      }
    }
    for (const auto sequence : checkpoints) {
      enqueue_inspection(newest->value("node_name", std::string{}), sequence);
      wait_for_inspections();
    }
    candidates = repository.LoadCandidates(db_path, service_id);
    candidates.erase(
        std::remove_if(candidates.begin(), candidates.end(), [&](const auto& candidate) {
          return !eligible_nodes.contains(candidate.value("node_name", std::string{}));
        }),
        candidates.end());
    for (auto& candidate : candidates) {
      candidate["endpoint_host"] =
          eligible_endpoints[candidate.value("node_name", std::string{})];
      candidate["endpoint_port"] = endpoint_port;
    }
  }
  return candidates;
}

HttpResponse KnowledgeVaultService::ElectService(
    const std::string& db_path,
    const HttpRequest& request) const {
  const auto body = ParseJsonBody(request);
  const std::string service_id = body.value("service_id", std::string("kv_default"));
  KnowledgeVaultServiceRepository repository;
  const auto reported_candidates = body.value("candidates", nlohmann::json::array());
  for (const auto& candidate : reported_candidates) {
    if (!candidate.is_object() || candidate.value("node_name", std::string{}).empty()) {
      return BuildJsonResponse(
          400,
          nlohmann::json{{"status", "invalid_candidate"},
                         {"message", "every candidate requires node_name"}});
    }
    repository.UpsertCandidate(
        db_path, service_id, candidate.value("node_name", std::string{}), candidate);
  }
  auto candidates = reported_candidates.empty()
      ? RefreshCandidates(db_path, service_id, body.value("image", DefaultKnowledgeImage()))
      : repository.LoadCandidates(db_path, service_id);
  candidates.erase(
      std::remove_if(candidates.begin(), candidates.end(), [](const auto& candidate) {
        const auto status = candidate.value("status", std::string{});
        return status != "ready" && status != "available";
      }),
      candidates.end());
  if (candidates.empty()) {
    HttpRequest apply;
    apply.method = "POST";
    apply.body = nlohmann::json{{"service_id", service_id}}.dump();
    auto response = ApplyService(db_path, apply);
    auto payload = nlohmann::json::parse(response.body);
    payload["selection_reason"] = "created_new_vault";
    response.body = payload.dump();
    return response;
  }

  const std::string forced_node = body.value("selected_node", std::string{});
  const bool force = body.value("force", false);
  if (!forced_node.empty() && !force) {
    return BuildJsonResponse(
        400,
        nlohmann::json{{"status", "force_confirmation_required"},
                       {"message", "selected_node requires force=true"}});
  }

  std::set<std::string> lineages;
  for (const auto& candidate : candidates) {
    const auto lineage = candidate.value("lineage_id", std::string{});
    if (!lineage.empty()) lineages.insert(lineage);
  }
  if (forced_node.empty() && lineages.size() != 1) {
    return BuildJsonResponse(
        409,
        nlohmann::json{{"status", "selection_required"},
                       {"reason", "multiple_or_missing_lineages"},
                       {"service_id", service_id},
                       {"candidates", candidates}});
  }

  std::ranges::sort(candidates, [](const auto& left, const auto& right) {
    const auto left_sequence = left.value(
        "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
    const auto right_sequence = right.value(
        "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
    if (left_sequence != right_sequence) return left_sequence > right_sequence;
    return left.value("node_name", std::string{}) < right.value("node_name", std::string{});
  });
  auto selected_candidate = candidates.front();
  if (!forced_node.empty()) {
    const auto selected_it = std::ranges::find_if(candidates, [&](const auto& candidate) {
      return candidate.value("node_name", std::string{}) == forced_node;
    });
    if (selected_it == candidates.end()) {
      return BuildJsonResponse(404, nlohmann::json{{"status", "candidate_not_found"}});
    }
    selected_candidate = *selected_it;
  } else {
    const auto checkpoints =
        selected_candidate.value("checkpoint_hashes", nlohmann::json::object());
    for (const auto& candidate : candidates) {
      const auto sequence = candidate.value(
          "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
      if (sequence == selected_candidate.value(
            "latest_event_sequence", naim::knowledge::KnowledgeSequence{0})) {
        if (candidate.value("head_event_hash", std::string{}) !=
            selected_candidate.value("head_event_hash", std::string{})) {
          return BuildJsonResponse(
              409,
              nlohmann::json{{"status", "selection_required"},
                             {"reason", "divergent_equal_sequence"},
                             {"candidates", candidates}});
        }
      } else if (sequence > 0 &&
                 checkpoints.value(std::to_string(sequence), std::string{}) !=
                     candidate.value("head_event_hash", std::string{})) {
        return BuildJsonResponse(
            409,
            nlohmann::json{{"status", "selection_required"},
                           {"reason", "ancestry_not_proven"},
                           {"candidates", candidates}});
      }
    }
  }

  HttpRequest apply;
  apply.method = "POST";
  apply.body = nlohmann::json{
      {"service_id", service_id},
      {"node_name", selected_candidate.value("node_name", std::string{})},
      {"lineage_id", selected_candidate.value("lineage_id", std::string{})},
      {"head_event_hash", selected_candidate.value("head_event_hash", std::string{})},
      {"latest_event_sequence", selected_candidate.value(
          "latest_event_sequence", naim::knowledge::KnowledgeSequence{0})},
  }.dump();
  auto response = ApplyService(db_path, apply);
  auto payload = nlohmann::json::parse(response.body);
  payload["selection_reason"] = forced_node.empty()
      ? "newest_verified_lineage_candidate"
      : "operator_forced_candidate";
  payload["selected_node"] = selected_candidate.value("node_name", std::string{});
  payload["lineage_id"] = selected_candidate.value("lineage_id", std::string{});
  payload["head_event_hash"] =
      selected_candidate.value("head_event_hash", std::string{});
  payload["latest_event_sequence"] = selected_candidate.value(
      "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
  payload["selected_candidate"] = selected_candidate;
  response.body = payload.dump();
  return response;
}

HttpResponse KnowledgeVaultService::StopService(
    const std::string& db_path,
    const HttpRequest& request) const {
  std::lock_guard placement_lock(knowledge_placement_mutex);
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
  return ProxyServiceRequestWithAccess(db_path, request, upstream_path, timeout_ms, nullptr);
}

HttpResponse KnowledgeVaultService::ProxyServiceRequest(
    const std::string& db_path, const HttpRequest& request,
    const std::string& upstream_path, int timeout_ms,
    const naim::knowledge::ClientSyncAccessContext& access) const {
  naim::knowledge::ClientSyncAccessCodec{}.Validate(access);
  return ProxyServiceRequestWithAccess(db_path, request, upstream_path, timeout_ms, &access);
}

HttpResponse KnowledgeVaultService::ProxyOwnerRequest(
    const std::string& db_path, const HttpRequest& request, const std::string& upstream_path,
    int timeout_ms, const std::vector<std::string>& protected_scopes) const {
  return ProxyServiceRequestWithAccess(db_path, request, upstream_path, timeout_ms, nullptr,
                                       nullptr, &protected_scopes);
}

HttpResponse KnowledgeVaultService::ProxyRetrievalRequest(const std::string& db_path,
    const HttpRequest& request, const std::string& upstream_path, int timeout_ms,
    const naim::knowledge::KnowledgeRetrievalTrace& trace,
    const std::vector<std::string>& protected_scopes) const {
  return ProxyServiceRequestWithAccess(db_path, request, upstream_path, timeout_ms, nullptr, &trace,
                                       &protected_scopes);
}

std::map<std::string, std::string> KnowledgeVaultService::RuntimeHeaders(
    const HttpRequest& request, const std::string& upstream_path,
    const naim::knowledge::ClientSyncAccessContext* access,
    const naim::knowledge::KnowledgeRetrievalTrace* trace,
    const std::vector<std::string>* protected_scopes) {
  std::map<std::string, std::string> headers;
  const std::string content_type = HeaderValue(request, "Content-Type");
  if (!content_type.empty()) {
    headers["Content-Type"] = content_type;
  }
  // Public request auth/context headers are not forwarded. Only this typed parameter
  // can add a context on the authenticated controller-to-runtime channel.
  if (access != nullptr) {
    headers["x-naim-knowledge-client-sync-access"] = naim::knowledge::ClientSyncAccessCodec{}.Serialize(*access).dump();
    headers["x-naim-knowledge-client-sync-mode"] = "subject";
  } else if (upstream_path == "/v1/client-sync/export" || upstream_path == "/v1/client-sync/push") {
    // This overload is reached only after the controller admits an operator
    // request. Missing subject context alone must not select global access.
    headers["x-naim-knowledge-client-sync-mode"] = "operator";
  }
  if (protected_scopes != nullptr) {
    nlohmann::json admitted = nlohmann::json::array();
    for (const auto& scope : *protected_scopes) {
      if (naim::knowledge::IsProtectedKnowledgeScope(scope)) admitted.push_back(scope);
    }
    if (!admitted.empty()) {
      headers[std::string(naim::knowledge::kProtectedScopesHeader)] = admitted.dump();
    }
  }
  if (trace != nullptr) {
    headers["x-naim-knowledge-retrieval-trace"] = nlohmann::json{
        {"request_id", trace->request_id}, {"trace_id", trace->trace_id},
        {"span_id", trace->span_id}, {"plane_id", trace->plane_id},
        {"scope_ids", trace->scope_ids}, {"origin", "model_retrieval"}}.dump();
  }
  return headers;
}

HttpResponse KnowledgeVaultService::ProxyServiceRequestWithAccess(
    const std::string& db_path, const HttpRequest& request,
    const std::string& upstream_path, int timeout_ms,
    const naim::knowledge::ClientSyncAccessContext* access,
    const naim::knowledge::KnowledgeRetrievalTrace* trace,
    const std::vector<std::string>* protected_scopes) const {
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
  const auto headers =
      RuntimeHeaders(request, upstream_path, access, trace, protected_scopes);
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
  if (IsControllerLocalRuntime(*record)) {
    auto response = SendDirectRuntime(
        *record, request.method, path, request.body, headers, effective_timeout_ms);
    response.headers["x-naim-knowledge-transport"] = "direct-loopback";
    RefreshCachedStatusFromMutationResponse(db_path, *record, request.method, response);
    return response;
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
    response.headers["x-naim-knowledge-transport"] = "hostd-runtime-proxy";
    RefreshCachedStatusFromMutationResponse(db_path, *record, request.method, response);
    return response;
  }
  auto response = SendDirectRuntime(*record, request.method, path, request.body, headers, effective_timeout_ms);
  response.headers["x-naim-knowledge-transport"] = "direct-http";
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
      "no connected storage-role node is available for Knowledge Vault");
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
    const std::map<std::string, std::string>& headers, int timeout_ms) const {
  std::vector<std::pair<std::string, std::string>> header_pairs;
  for (const auto& [key, value] : headers) {
    // The service credential is never inherited from a public request.
    if (key != "x-naim-knowledge-service-token") header_pairs.emplace_back(key, value);
  }
  header_pairs.emplace_back("x-naim-knowledge-service-token",
                           naim::security::OperatorServiceTokenReader{}.KnowledgeFromEnvironment());
  return SendControllerHttpRequest(
      ParseControllerEndpointTarget(
          record.endpoint_host + ":" + std::to_string(record.endpoint_port)),
      method,
      upstream_path,
      body,
      header_pairs, timeout_ms);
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
  assignment.max_attempts = 1;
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
  store.UpdateHostAssignmentStatus(
      assignment_id,
      naim::HostAssignmentStatus::Superseded,
      "superseded after knowledge vault proxy timeout");
  store.CompactCompletedProxyAssignmentPayload(assignment_id);
  return BuildJsonResponse(
      504,
      nlohmann::json{
          {"status", "error"},
          {"code", "knowledge_vault_proxy_timeout"},
          {"message", "timed out waiting for hostd knowledge vault proxy response"}});
}

HttpResponse KnowledgeVaultService::MaintainDefaultVault(
    const std::string& db_path, const std::string& path) const {
  const auto record = KnowledgeVaultServiceRepository{}.LoadService(db_path, "kv_default");
  if (!record.has_value()) {
    // A controller may manage only plane-specific vaults. Do not select a different
    // vault implicitly, especially for the destructive cleanup operation.
    return BuildJsonResponse(200, {{"status", "skipped"},
                                   {"reason", "default_vault_not_configured"}});
  }
  try {
    return IsLoopbackEndpointHost(record->endpoint_host)
               ? SendHostdRuntimeProxy(db_path, *record, "POST", path, "", {},
                                      kHostdRuntimeProxyTimeoutMs)
               : SendDirectRuntime(*record, "POST", path, {}, {});
  } catch (const std::exception&) {
    return BuildJsonResponse(503, {{"status", "error"},
                                   {"code", "knowledge_vault_not_available"},
                                   {"message", "the configured knowledge service is not available"}});
  }
}

HttpResponse KnowledgeVaultService::RecalculationUsageIndexs(const std::string& db_path) const {
  return MaintainDefaultVault(db_path, "/v1/recalcUsageIdeces");
}

HttpResponse KnowledgeVaultService::CleanUnusageData(const std::string& db_path) const {
  return MaintainDefaultVault(db_path, "/v1/cleanUnusageData");
}

}  // namespace naim::controller
