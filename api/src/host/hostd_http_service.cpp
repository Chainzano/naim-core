#include "naim/api/host/hostd_http_service.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "naim/api/http/route_actions.h"
#include "naim/control/host/host_assignment_claims.h"
#include "naim/control/host/host_assignment_reports.h"
#include "naim/control/host/hostd_session_store.h"
#include "naim/control/host/model_file_requests.h"
#include "naim/control/host/node_link_address.h"
#include "naim/control/host/node_peer_links.h"
#include "naim/control/host/node_report.h"
#include "naim/control/host/node_transfer_tickets.h"
#include "naim/control/infra/controller_action.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_budget_exchange.h"
#include "naim/control/training/training_controller_checks.h"
#include "naim/control/training/training_uploads.h"
#include "naim/core/host_protocol_limits.h"
#include "naim/http/http_message_support.h"
#include "naim/runtime/runtime_status.h"
#include "naim/security/control_node_key.h"
#include "naim/security/crypto_utils.h"
#include "naim/security/host_session_protocol.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"
#include "naim/text/json_depth.h"

namespace naim::controller {

using nlohmann::json;

namespace {

std::optional<std::string> FindQueryStringValue(
    const HttpRequest& request,
    const std::string& key) {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return it->second;
}

std::string BuildHostRequestAad(
    const std::string& message_type,
    const std::string& node_name,
    std::int64_t sequence_number) {
  return "request\n" + message_type + "\n" + node_name + "\n" +
         std::to_string(sequence_number);
}

std::string BuildHostResponseAad(
    const std::string& message_type,
    const std::string& node_name,
    std::int64_t sequence_number) {
  return "response\n" + message_type + "\n" + node_name + "\n" +
         std::to_string(sequence_number);
}

json BuildAssignmentPayloadItem(const naim::HostAssignment& assignment) {
  json progress = nullptr;
  if (!assignment.progress_json.empty() && assignment.progress_json != "{}") {
    progress = json::parse(assignment.progress_json);
  }
  return json{
      {"id", assignment.id},
      {"node_name", assignment.node_name},
      {"plane_name", assignment.plane_name},
      {"desired_generation", assignment.desired_generation},
      {"attempt_count", assignment.attempt_count},
      {"max_attempts", assignment.max_attempts},
      {"assignment_type", assignment.assignment_type},
      {"desired_state_json", assignment.desired_state_json},
      {"artifacts_root", assignment.artifacts_root},
      {"status", naim::ToString(assignment.status)},
      {"status_message", assignment.status_message},
      {"progress", progress},
  };
}

naim::HostObservation ParseHostObservationPayload(const json& payload) {
  naim::HostObservation observation;
  observation.node_name = payload.value("node_name", std::string{});
  observation.plane_name = payload.value("plane_name", std::string{});
  if (payload.contains("applied_generation") &&
      !payload.at("applied_generation").is_null()) {
    observation.applied_generation = payload.at("applied_generation").get<int>();
  }
  if (payload.contains("last_assignment_id") &&
      !payload.at("last_assignment_id").is_null()) {
    observation.last_assignment_id = payload.at("last_assignment_id").get<int>();
  }
  observation.status = naim::ParseHostObservationStatus(
      payload.value("status", std::string("idle")));
  observation.status_message = payload.value("status_message", std::string{});
  observation.observed_state_json =
      payload.value("observed_state_json", std::string{});
  observation.runtime_status_json =
      payload.value("runtime_status_json", std::string{});
  observation.instance_runtime_json =
      payload.value("instance_runtime_json", std::string{});
  observation.gpu_telemetry_json =
      payload.value("gpu_telemetry_json", std::string{});
  observation.disk_telemetry_json =
      payload.value("disk_telemetry_json", std::string{});
  observation.network_telemetry_json =
      payload.value("network_telemetry_json", std::string{});
  observation.cpu_telemetry_json =
      payload.value("cpu_telemetry_json", std::string{});
  observation.heartbeat_at = payload.value("heartbeat_at", std::string{});
  return observation;
}

json BuildDiskRuntimeStatePayloadItem(const naim::DiskRuntimeState& state) {
  return json{
      {"disk_name", state.disk_name},
      {"plane_name", state.plane_name},
      {"node_name", state.node_name},
      {"image_path", state.image_path},
      {"filesystem_type", state.filesystem_type},
      {"loop_device", state.loop_device},
      {"mount_point", state.mount_point},
      {"runtime_state", state.runtime_state},
      {"attached_at", state.attached_at},
      {"mounted_at", state.mounted_at},
      {"last_verified_at", state.last_verified_at},
      {"status_message", state.status_message},
      {"updated_at", state.updated_at},
  };
}

naim::DiskRuntimeState ParseDiskRuntimeStatePayload(const json& payload) {
  naim::DiskRuntimeState state;
  state.disk_name = payload.value("disk_name", std::string{});
  state.plane_name = payload.value("plane_name", std::string{});
  state.node_name = payload.value("node_name", std::string{});
  state.image_path = payload.value("image_path", std::string{});
  state.filesystem_type = payload.value("filesystem_type", std::string{});
  state.loop_device = payload.value("loop_device", std::string{});
  state.mount_point = payload.value("mount_point", std::string{});
  state.runtime_state = payload.value("runtime_state", std::string{});
  state.attached_at = payload.value("attached_at", std::string{});
  state.mounted_at = payload.value("mounted_at", std::string{});
  state.last_verified_at = payload.value("last_verified_at", std::string{});
  state.status_message = payload.value("status_message", std::string{});
  return state;
}

}  // namespace

HostdHttpService::HostdHttpService(HostdHttpSupport support)
    : support_(std::move(support)) {}

std::optional<HttpResponse> HostdHttpService::HandleRequest(
    const std::string& db_path,
    const naim::controller::RoutedRequest& request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"node-agent.register", &HostdHttpService::HandleRegister},
      {"system.nodes", &HostdHttpService::HandleHosts},
      {"nodes.create", &HostdHttpService::HandleHosts},
      {"nodes.peer-links", &HostdHttpService::HandlePeerLinks},
      {"node-agent.file-transfer.create", &HostdHttpService::HandleFileTransferTickets},
      {"node-agent.file-transfer.validate", &HostdHttpService::HandleFileTransferTicketValidate},
      {"node-agent.image-transfer.create", &HostdHttpService::HandleImageTransferTickets},
      {"node-agent.controller-checks", &HostdHttpService::HandleControllerCheckExchange},
      {"node-agent.training-budget", &HostdHttpService::HandleTrainingBudgetExchange},
      {"node-agent.training-uploads", &HostdHttpService::HandleTrainingUploadExchange},
      {"node-agent.file-upload.create", &HostdHttpService::HandleFileUploadTickets},
      {"node-agent.file-upload.validate", &HostdHttpService::HandleFileUploadTicketValidate},
      {"node-agent.session.open", &HostdHttpService::HandleSessionOpen},
      {"node-agent.session.heartbeat", &HostdHttpService::HandleSessionHeartbeat},
      {"node-agent.assignments.next", &HostdHttpService::HandleNextAssignment},
      {"node-agent.model-chunks.request", &HostdHttpService::HandleModelArtifactChunkRequest},
      {"node-agent.model-chunks.poll", &HostdHttpService::HandleModelArtifactChunkPoll},
      {"node-agent.model-manifest.request", &HostdHttpService::HandleModelArtifactManifestRequest},
      {"node-agent.model-manifest.poll", &HostdHttpService::HandleModelArtifactManifestPoll},
      {"node-agent.observations", &HostdHttpService::HandleObservations},
      {"node-agent.telemetry", &HostdHttpService::HandleTelemetry},
      {"node-agent.events", &HostdHttpService::HandleEvents},
      {"node-agent.disk-state.read", &HostdHttpService::HandleDiskRuntimeState},
      {"node-agent.disk-state.write", &HostdHttpService::HandleDiskRuntimeState},
      {"node-agent.disk-state.load", &HostdHttpService::HandleDiskRuntimeStateLoad},
  };
  static const naim::controller::RouteActions<RoutedAction> routed_actions{
      {"nodes.revoke", &HostdHttpService::HandleHostRevoke},
      {"nodes.rotate-key", &HostdHttpService::HandleHostRotateKey},
      {"nodes.reset-onboarding", &HostdHttpService::HandleHostResetOnboarding},
      {"nodes.storage-role", &HostdHttpService::HandleHostStorageRole},
      {"nodes.pool", &HostdHttpService::HandleHostPool},
      {"node-agent.assignments.report", &HostdHttpService::HandleAssignmentAction},
  };
  if (const auto* action = actions.FindPath(request)) {
    return (this->**action)(db_path, request.http());
  }
  if (const auto* action = routed_actions.FindPath(request)) {
    return (this->**action)(db_path, request);
  }
  return std::nullopt;
}

namespace {

class HostdRequestContext {
 public:
   HostdRequestContext(const HostdHttpSupport &support,
                       const std::string &db_path)
       : support_(support), db_path_(db_path), store_(db_path),
         sessions_(db_path) {
     store_.Initialize();
   }

  naim::ControllerStore& store() { return store_; }

  HttpResponse Json(
      int status_code,
      const json& payload,
      const std::map<std::string, std::string>& headers = {}) const {
    return support_.build_json_response(status_code, payload, headers);
  }

  std::optional<naim::RegisteredHostRecord> Authenticate(
      const HttpRequest& request,
      const std::optional<std::string>& expected_node_name = std::nullopt) {
    const auto token_it = request.headers.find("x-naim-host-session");
    if (token_it == request.headers.end() || token_it->second.empty()) {
      return std::nullopt;
    }
    const auto node_name_it = request.headers.find("x-naim-host-node");
    if (node_name_it == request.headers.end() || node_name_it->second.empty()) {
      return std::nullopt;
    }
    const auto host = store_.LoadRegisteredHost(node_name_it->second);
    if (!host.has_value()) {
      return std::nullopt;
    }
    if (expected_node_name.has_value() && *expected_node_name != host->node_name) {
      return std::nullopt;
    }
    if (host->registration_state != "registered") {
      return std::nullopt;
    }
    session_ = sessions_.Authenticate(host->node_name, token_it->second,
                                      support_.utc_now_sql_timestamp());
    if (!session_ || session_->epoch != host->session_token ||
        session_->key_fingerprint !=
            naim::ComputeKeyFingerprintHex(host->public_key_base64))
      return std::nullopt;
    return host;
  }

  void UpdateHeartbeat(const naim::RegisteredHostRecord &host) {
    if (!session_)
      throw std::runtime_error("invalid or missing host session");
    sessions_.UpdateHeartbeat(*session_, host.session_state,
                              host.status_message,
                              support_.utc_now_sql_timestamp(),
                              support_.sql_timestamp_after_seconds(600));
  }

  void UpdateInventory(const naim::RegisteredHostRecord &host,
                       std::optional<bool> storage_role = std::nullopt) {
    if (!session_)
      throw std::runtime_error("invalid or missing host session");
    sessions_.UpdateInventory(*session_, host.derived_role, host.role_reason,
                              host.last_inventory_scan_at,
                              host.capabilities_json, storage_role);
  }

  json ParseEncryptedBody(
      const HttpRequest& request,
      naim::RegisteredHostRecord* host,
      const std::string& message_type) {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    if (!body.value("encrypted", false)) {
      return body;
    }
    const std::int64_t sequence_number =
        body.value("sequence_number", static_cast<std::int64_t>(0));
    if (!session_ || sequence_number <= session_->request_sequence) {
      throw std::runtime_error("stale or replayed host session request");
    }
    const naim::EncryptedEnvelope envelope{
        body.value("nonce", std::string{}),
        body.value("ciphertext", std::string{}),
    };
    const std::string decrypted = naim::DecryptEnvelopeBase64(
        envelope, session_->token,
        BuildHostRequestAad(message_type, host->node_name, sequence_number));
    sessions_.ConsumeRequest(*session_, sequence_number,
                             support_.utc_now_sql_timestamp(),
                             support_.sql_timestamp_after_seconds(600));
    session_->request_sequence = sequence_number;
    if (decrypted.empty()) {
      return json::object();
    }
    if (naim::JsonDepth::IsTooDeep(decrypted)) {
      throw std::invalid_argument("the host message has too many levels of objects and arrays");
    }
    return json::parse(decrypted);
  }

  HttpResponse EncryptedResponse(
      naim::RegisteredHostRecord* host,
      const std::string& message_type,
      const json& payload) {
    if (!session_)
      throw std::runtime_error("invalid or missing host session");
    const std::string response_session_token = session_->token;
    const std::string response_node_name = host->node_name;
    const auto response_sequence =
        sessions_.NextResponse(*session_, support_.utc_now_sql_timestamp());
    const naim::EncryptedEnvelope envelope = naim::EncryptEnvelopeBase64(
        payload.dump(), response_session_token,
        BuildHostResponseAad(message_type, response_node_name,
                             response_sequence));
    return Json(200, json{
                         {"encrypted", true},
                         {"sequence_number", response_sequence},
                         {"nonce", envelope.nonce_base64},
                         {"ciphertext", envelope.ciphertext_base64},
                     });
  }

  // A refusal is not encrypted. The node reads its status code.
  HttpResponse Answer(
      naim::RegisteredHostRecord* host,
      const std::string& message_type,
      const naim::controller::ServiceResult& result) {
    if (result.outcome == naim::controller::ServiceOutcome::Ok) {
      return EncryptedResponse(host, message_type, result.payload);
    }
    return Json(naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload);
  }

  // The fingerprint that the node compares with its trusted one. The operator can
  // give another value for a node with "node connect". The value never comes from
  // the node.
  std::string ControlNodeFingerprint(const naim::RegisteredHostRecord& host) const {
    if (!host.controller_public_key_fingerprint.empty()) {
      return host.controller_public_key_fingerprint;
    }
    const auto state_root = std::filesystem::path(db_path_).parent_path();
    try {
      return naim::ControlNodeKey::Fingerprint(state_root);
    } catch (const std::exception& error) {
      // With an empty value, a node that trusts a fingerprint refuses this
      // control node. The other nodes do not need the key.
      static std::once_flag logged;
      std::call_once(logged, [&] {
        std::cerr << "[naim-controller] the key of the control node is not usable, so nodes that "
                     "trust its fingerprint cannot connect: "
                  << naim::ControlNodeKey::PublicKeyFile(state_root) << ": " << error.what()
                  << "\n";
      });
      return {};
    }
  }

  naim::controller::HostRegistryService MakeHostRegistryService() const {
    return naim::controller::HostRegistryService(
        db_path_, support_.host_registry_event_sink());
  }

  void EmitHostRegistryEvent(
      const std::string& event_type,
      const std::string& message,
      const json& payload,
      const std::string& node_name,
      const std::string& severity) {
    support_.host_registry_event_sink()(
        store_, event_type, message, payload, node_name, severity);
  }

  const HostdHttpSupport& support() const { return support_; }

 private:
  const HostdHttpSupport& support_;
  std::string db_path_;
  naim::ControllerStore store_;
  naim::controller::HostdSessionStore sessions_;
  std::optional<naim::controller::HostdSession> session_;
};

}  // namespace

template <typename Operation>
HttpResponse HostdHttpService::HandleNodeRequest(
    const std::string& db_path,
    const HttpRequest& request,
    const std::string& message_type,
    const Operation& operation) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body = context.ParseEncryptedBody(request, &host, message_type);
    return context.Answer(
        &host, message_type, operation(context.store(), host.node_name, body));
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleRegister(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string node_name = body.value("node_name", std::string{});
    if (node_name.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}},
          {});
    }
    HostdRequestContext context(support_, db_path);
    auto current = context.store().LoadRegisteredHost(node_name);
    if (!current.has_value()) {
      return context.Json(
          404,
          json{{"status", "not_found"},
               {"message", "host node is not provisioned"}});
    }
    naim::RegisteredHostRecord host = *current;
    const std::string onboarding_key = body.value("onboarding_key", std::string{});
    if (host.onboarding_key_hash.empty()) {
      return context.Json(
          409,
          json{{"status", "conflict"},
               {"message", "host node does not accept onboarding registration"}});
    }
    if (onboarding_key.empty() ||
        naim::ComputeSha256Hex(onboarding_key) != host.onboarding_key_hash) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid onboarding key"}});
    }
    host.node_name = node_name;
    host.advertised_address =
        body.value("advertised_address", host.advertised_address);
    host.public_key_base64 =
        body.value("public_key_base64", host.public_key_base64);
    host.transport_mode = body.value(
        "transport_mode",
        host.transport_mode.empty() ? "out" : host.transport_mode);
    host.execution_mode = body.value(
        "execution_mode",
        host.execution_mode.empty() ? std::string("mixed") : host.execution_mode);
    naim::ParseHostExecutionMode(host.execution_mode);
    host.registration_state = body.value(
        "registration_state",
        std::string("registered"));
    host.onboarding_key_hash.clear();
    host.onboarding_state = "completed";
    host.session_state = body.value(
        "session_state",
        host.session_state.empty() ? "disconnected" : host.session_state);
    host.session_token.clear();
    host.session_expires_at.clear();
    host.capabilities_json = body.value("capabilities_json", std::string("{}"));
    host.status_message = body.value(
        "status_message", std::string("registered via host-agent API"));
    const auto fingerprint = context.ControlNodeFingerprint(host);
    context.store().UpsertRegisteredHost(host);
    context.EmitHostRegistryEvent(
        "registered",
        "registered host node",
        json{{"transport_mode", host.transport_mode},
             {"execution_mode", host.execution_mode}},
        node_name,
        "info");
    return context.Json(
        200,
        json{{"service", "naim-controller"},
             {"node_name", node_name},
             {"registration_state", host.registration_state},
             {"controller_public_key_fingerprint",
              fingerprint.empty() ? json(nullptr) : json(fingerprint)}});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleHosts(
    const std::string& db_path,
    const HttpRequest& request) const {
  try {
    HostdRequestContext context(support_, db_path);
    if (request.method == "POST") {
      const json body = HttpMessageSupport::ParseJsonBody(request);
      const std::string node_name = body.value("node_name", std::string{});
      if (node_name.empty()) {
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message", "missing required field 'node_name'"}});
      }
      try {
        return context.Json(
            200, context.MakeHostRegistryService().ProvisionHostPayload(node_name));
      } catch (const std::invalid_argument& error) {
        return context.Json(
            409, json{{"status", "conflict"}, {"message", error.what()}});
      }
    }
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return context.Json(
        200,
        context.MakeHostRegistryService().BuildPayload(
            FindQueryStringValue(request, "node")));
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandlePeerLinks(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "GET") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    return context.Json(
        200,
        naim::controller::NodePeerLinks(context.store())
            .BuildPayload(FindQueryStringValue(request, "node")));
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleFileTransferTickets(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "file-transfer-tickets/create",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::NodeTransferTickets(db_path, store).IssueFiles(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleImageTransferTickets(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "image-transfer-tickets/create",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::NodeTransferTickets(db_path, store).IssueImage(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleFileTransferTicketValidate(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "file-transfer-tickets/validate",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::NodeTransferTickets(db_path, store).CheckDownload(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleFileUploadTickets(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "file-upload-tickets/create",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::NodeTransferTickets(db_path, store).IssueUpload(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleFileUploadTicketValidate(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "file-upload-tickets/validate",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::NodeTransferTickets(db_path, store).CheckUpload(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleHostRevoke(
    const std::string& db_path,
    const naim::controller::RoutedRequest& routed) const {
  const HttpRequest& request = routed.http();
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  const std::string node_name = routed.Argument("id");
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::optional<std::string> message =
        body.contains("message") && body["message"].is_string()
            ? std::make_optional(body["message"].get<std::string>())
            : std::nullopt;
    const auto service =
        naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
    return support_.build_json_response(
        200,
        naim::controller::BuildControllerActionPayload(
            naim::controller::RunControllerActionResult(
                "revoke-hostd",
                [&](std::ostream& out) { return service.RevokeHost(out, node_name, message); })),
        {});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleHostRotateKey(
    const std::string& db_path,
    const naim::controller::RoutedRequest& routed) const {
  const HttpRequest& request = routed.http();
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  const std::string node_name = routed.Argument("id");
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string public_key_base64 =
        body.value("public_key_base64", std::string{});
    if (public_key_base64.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'public_key_base64'"}},
          {});
    }
    const std::optional<std::string> message =
        body.contains("message") && body["message"].is_string()
            ? std::make_optional(body["message"].get<std::string>())
            : std::nullopt;
    const auto service =
        naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
    return support_.build_json_response(
        200,
        naim::controller::BuildControllerActionPayload(
            naim::controller::RunControllerActionResult(
                "rotate-hostd-key",
                [&](std::ostream& out) {
                  return service.RotateHostKey(
                      out, node_name, public_key_base64, message);
                })),
        {});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleHostResetOnboarding(
    const std::string& db_path,
    const naim::controller::RoutedRequest& routed) const {
  const HttpRequest& request = routed.http();
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  const std::string node_name = routed.Argument("id");
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::optional<std::string> message =
        body.contains("message") && body["message"].is_string()
            ? std::make_optional(body["message"].get<std::string>())
            : std::nullopt;
    const auto service =
        naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
    return support_.build_json_response(
        200,
        service.ResetHostOnboardingPayload(node_name, message),
        {});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        409,
        json{{"status", "conflict"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleHostStorageRole(
    const std::string& db_path,
    const naim::controller::RoutedRequest& routed) const {
  const HttpRequest& request = routed.http();
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  const std::string node_name = routed.Argument("id");
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    std::optional<bool> enabled;
    if (body.contains("enabled") && body["enabled"].is_boolean()) {
      enabled = body["enabled"].get<bool>();
    } else if (const auto query_enabled = FindQueryStringValue(request, "enabled");
               query_enabled.has_value()) {
      if (*query_enabled == "true" || *query_enabled == "1" ||
          *query_enabled == "enabled") {
        enabled = true;
      } else if (*query_enabled == "false" || *query_enabled == "0" ||
                 *query_enabled == "disabled") {
        enabled = false;
      }
    }
    if (!enabled.has_value()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required boolean field or query "
                           "parameter 'enabled'"}},
          {});
    }
    std::optional<std::string> message;
    if (body.contains("message") && body["message"].is_string()) {
      message = body["message"].get<std::string>();
    } else {
      message = FindQueryStringValue(request, "message");
    }
    const auto service =
        naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
    return support_.build_json_response(
        200,
        service.SetHostStorageRolePayload(
            node_name,
            *enabled,
            message),
        {});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        409,
        json{{"status", "conflict"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleHostPool(
    const std::string& db_path,
    const naim::controller::RoutedRequest& routed) const {
  const HttpRequest& request = routed.http();
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  const std::string node_name = routed.Argument("id");
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    if (!body.contains("pool") || !(body["pool"].is_string() || body["pool"].is_null())) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'pool' (string, or null to remove)"}},
          {});
    }
    const std::string pool = body["pool"].is_null() ? "" : body["pool"].get<std::string>();
    const auto service =
        naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
    return support_.build_json_response(200, service.SetHostPoolPayload(node_name, pool), {});
  } catch (const std::invalid_argument& error) {
    return support_.build_json_response(
        400, json{{"status", "bad_request"}, {"message", error.what()}}, {});
  } catch (const std::out_of_range& error) {
    return support_.build_json_response(
        404, json{{"status", "not_found"}, {"message", error.what()}}, {});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleSessionOpen(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string node_name = body.value("node_name", std::string{});
    if (node_name.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}},
          {});
    }
    HostdRequestContext context(support_, db_path);
    auto current = context.store().LoadRegisteredHost(node_name);
    if (!current.has_value()) {
      return context.Json(
          404,
          json{{"status", "not_found"},
               {"message", "host node is not registered"}});
    }
    const std::string timestamp = body.value("timestamp", std::string{});
    const std::string nonce = body.value("nonce", std::string{});
    const std::string signature = body.value("signature", std::string{});
    if (timestamp.empty() || nonce.empty() || signature.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required session handshake fields"}});
    }
    if (current->public_key_base64.empty()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "registered host is missing public key"}});
    }
    try {
      const auto request_time = static_cast<std::time_t>(std::stoll(timestamp));
      const auto now = std::time(nullptr);
      const auto age = now >= request_time ? now - request_time : request_time - now;
      if (age > 60) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "host session timestamp is outside the allowed window"}});
      }
    } catch (const std::exception&) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "host session timestamp must be Unix epoch seconds"}});
    }
    const auto client = body.value("client_id", std::string{});
    if (client.size() != 32 ||
        !std::all_of(client.begin(), client.end(), [](unsigned char c) {
          return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }))
      return context.Json(
          400, {{"message", "A signed worker client identifier is required."}});
    if ((body.contains("force_rekey") &&
         !body.at("force_rekey").is_boolean()) ||
        (body.contains("supports_session_resume") &&
         !body.at("supports_session_resume").is_boolean()))
      return context.Json(
          400, {{"message", "Worker session options must be boolean."}});
    const bool force_rekey = body.value("force_rekey", false);
    const bool supports_session_resume =
        body.value("supports_session_resume", true);
    const std::string signed_message =
        naim::HostSessionOpenMessage(node_name, client, timestamp, nonce,
                                     force_rekey, supports_session_resume);
    if (!naim::VerifyDetachedBase64(
            signed_message, signature, current->public_key_base64)) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid host session signature"}});
    }
    if (!context.store().ConsumeHostSessionNonce(
            node_name, nonce, support_.sql_timestamp_after_seconds(120))) {
      return context.Json(
          409,
          json{{"status", "conflict"},
               {"message", "host session nonce was already used"}});
    }
    const auto session = naim::controller::HostdSessionStore(db_path).Open(
        node_name, current->public_key_base64, client,
        force_rekey || !supports_session_resume,
        support_.utc_now_sql_timestamp(),
        support_.sql_timestamp_after_seconds(600));
    current = context.store().LoadRegisteredHost(node_name);
    return context.Json(200,
                        json{
                            {"service", "naim-controller"},
                            {"node_name", node_name},
                            {"session_state", current->session_state},
                            {"last_session_at", current->last_session_at},
                            {"session_token", session.token},
                            {"controller_public_key_fingerprint",
                             context.ControlNodeFingerprint(*current)},
                            {"host_sequence", session.request_sequence},
                            {"controller_sequence", session.response_sequence},
                        });
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleSessionHeartbeat(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto current = *authenticated;
    const json decrypted =
        context.ParseEncryptedBody(request, &current, "session/heartbeat");
    const std::string node_name =
        decrypted.value("node_name", current.node_name);
    if (node_name.empty() || node_name != current.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for host heartbeat"}});
    }
    current.session_state =
        decrypted.value("session_state", std::string("connected"));
    current.last_heartbeat_at = support_.utc_now_sql_timestamp();
    current.last_session_at = current.last_heartbeat_at;
    current.status_message =
        decrypted.value("status_message", std::string("heartbeat"));
    context.UpdateHeartbeat(current);
    if (decrypted.contains("link_address") &&
        decrypted.at("link_address").is_string()) {
      if (const auto capabilities = naim::controller::NodeLinkAddress::Update(
              current.capabilities_json, decrypted.at("link_address").get<std::string>())) {
        current.capabilities_json = *capabilities;
        context.UpdateInventory(current);
      }
    }
    return context.EncryptedResponse(
        &current,
        "session/heartbeat",
        json{
            {"service", "naim-controller"},
            {"node_name", node_name},
            {"session_state", current.session_state},
            {"last_heartbeat_at", current.last_heartbeat_at},
        });
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleNextAssignment(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  const naim::controller::HostAssignmentClaims claims(db_path);
  std::optional<naim::HostAssignment> assignment;
  try {
    HostdRequestContext context(support_, db_path);
    std::optional<std::string> node_name;
    std::optional<naim::RegisteredHostRecord> authenticated;
    int wait_ms = 15000;
    std::string preferred_control_transport = "http-long-poll";
    authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json decrypted =
        context.ParseEncryptedBody(request, &host, "assignments/next");
    node_name = decrypted.contains("node_name")
                    ? std::optional<std::string>(
                          decrypted.value("node_name", std::string{}))
                    : node_name;
    wait_ms = std::clamp(
        decrypted.value("wait_ms", wait_ms),
        1000,
        naim::host_protocol_limits::kAssignmentLongPollMaximumMs);
    preferred_control_transport = decrypted.value(
        "preferred_control_transport",
        preferred_control_transport);
    if (preferred_control_transport != "http-long-poll") {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "hostd assignment protocol requires http-long-poll"}});
    }
    authenticated = host;
    if (!node_name.has_value() || node_name->empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required query parameter 'node'"}});
    }
    if (*node_name != host.node_name) {
      return context.Json(
          403, {{"status", "forbidden"},
                {"message",
                 "Assignment node must match the authenticated worker."}});
    }
    const auto started_at = std::chrono::steady_clock::now();
    assignment = claims.ClaimNext(
        context.store(), *node_name,
        {.control_only = decrypted.value("control_only", false),
         .workspace_release_allowed = decrypted.value("workspace_release_allowed", true),
         .busy_plane = decrypted.value("busy_plane", std::string{}),
         .download_allowed = decrypted.value("download_allowed", true)},
        std::chrono::milliseconds(wait_ms));
    const auto waited_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_at)
            .count());
    const json payload{
        {"service", "naim-controller"},
        {"node_name", *node_name},
        {"transport_mode", "http-long-poll"},
        {"preferred_control_transport", preferred_control_transport},
        {"wait_ms", wait_ms},
        {"waited_ms", waited_ms},
        {"assignment",
         assignment.has_value() ? BuildAssignmentPayloadItem(*assignment)
                                : json(nullptr)},
    };
    auto response_host = *authenticated;
    return context.EncryptedResponse(&response_host, "assignments/next", payload);
  } catch (const std::exception& error) {
    if (assignment.has_value()) {
      claims.Return(*assignment, error.what());
    }
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleAssignmentAction(
    const std::string& db_path,
    const naim::controller::RoutedRequest& routed) const {
  const HttpRequest& request = routed.http();
  const int assignment_id = std::stoi(routed.Argument("id"));
  const std::string& action = routed.Argument("action");
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto assignment = context.store().LoadHostAssignment(assignment_id);
    if (!assignment.has_value()) {
      return context.Json(
          404,
          json{{"status", "not_found"}, {"message", "assignment not found"}});
    }
    const auto authenticated =
        context.Authenticate(request, assignment->node_name);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const std::string message_type =
        "assignments/" + std::to_string(assignment_id) + "/" + action;
    const json body = context.ParseEncryptedBody(request, &host, message_type);
    const std::string status_message =
        body.value("status_message", std::string{});
    const naim::controller::HostAssignmentReports reports(db_path, context.store(),
                                                          support_.settings());
    if (action == "progress") {
      return context.EncryptedResponse(
          &host, message_type, reports.Progress(*assignment, body));
    }
    if (action == "applied") {
      return context.EncryptedResponse(
          &host, message_type, reports.Applied(*assignment, status_message));
    }
    if (action == "failed") {
      return context.EncryptedResponse(
          &host,
          message_type,
          reports.Failed(*assignment, status_message, body.value("retry", false)));
    }
    return context.Json(404, json{{"status", "not_found"}});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleModelArtifactChunkRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "model-artifacts/chunks/request",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::ModelFileRequests(store).RequestChunk(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleModelArtifactChunkPoll(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "model-artifacts/chunks/poll",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::ModelFileRequests(store).ReadChunk(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleModelArtifactManifestRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "model-artifacts/manifest/request",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::ModelFileRequests(store).RequestManifest(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleModelArtifactManifestPoll(
    const std::string& db_path,
    const HttpRequest& request) const {
  return HandleNodeRequest(
      db_path, request, "model-artifacts/manifest/poll",
      [&](naim::ControllerStore& store, const std::string& node_name, const json& body) {
        return naim::controller::ModelFileRequests(store).ReadManifest(node_name, body);
      });
}

HttpResponse HostdHttpService::HandleObservations(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "observations/upsert");
    const auto observation = ParseHostObservationPayload(body);
    if (observation.node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}});
    }
    if (host.node_name != observation.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for host observation"}});
    }
    if (const auto inventory =
            naim::controller::NodeReport(context.store()).Record(observation, body)) {
      context.UpdateInventory(inventory->host, inventory->storage_role);
    }
    return context.EncryptedResponse(
        &host,
        "observations/upsert",
        json{{"service", "naim-controller"},
             {"node_name", observation.node_name},
             {"updated", true}});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleTelemetry(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "telemetry/upsert");
    const auto frame = naim::DeserializeHostTelemetryFrameJson(body.dump());
    if (frame.node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}});
    }
    if (host.node_name != frame.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for host telemetry"}});
    }
    const bool updated = support_.telemetry().Upsert(frame);
    return context.EncryptedResponse(
        &host,
        "telemetry/upsert",
        json{{"service", "naim-controller"},
             {"node_name", frame.node_name},
             {"updated", updated},
             {"sequence", frame.sequence}});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleEvents(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body = context.ParseEncryptedBody(request, &host, "events/append");
    const std::string node_name = body.value("node_name", std::string{});
    if (!node_name.empty() && node_name != host.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for event append"}});
    }
    context.store().AppendEvent(naim::EventRecord{
        0,
        body.value("plane_name", std::string{}),
        body.value("node_name", std::string{}),
        body.value("worker_name", std::string{}),
        body.contains("assignment_id") && !body.at("assignment_id").is_null()
            ? std::optional<int>(body.at("assignment_id").get<int>())
            : std::nullopt,
        body.contains("rollout_action_id") &&
                !body.at("rollout_action_id").is_null()
            ? std::optional<int>(body.at("rollout_action_id").get<int>())
            : std::nullopt,
        body.value("category", std::string{}),
        body.value("event_type", std::string{}),
        body.value("severity", std::string("info")),
        body.value("message", std::string{}),
        body.value("payload_json", std::string("{}")),
        "",
    });
    return context.EncryptedResponse(
        &host,
        "events/append",
        json{{"service", "naim-controller"}, {"appended", true}});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleDiskRuntimeState(
    const std::string& db_path,
    const HttpRequest& request) const {
  try {
    HostdRequestContext context(support_, db_path);
    if (request.method == "GET") {
      const auto disk_name = FindQueryStringValue(request, "disk_name");
      const auto node_name = FindQueryStringValue(request, "node");
      if (!disk_name.has_value() || !node_name.has_value()) {
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message",
                  "missing required query parameters 'disk_name' and 'node'"}});
      }
      const auto authenticated = context.Authenticate(request, *node_name);
      if (!authenticated.has_value()) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "invalid or missing host session"}});
      }
      const auto runtime_state =
          context.store().LoadDiskRuntimeState(*disk_name, *node_name);
      return context.Json(
          200,
          json{{"service", "naim-controller"},
               {"runtime_state",
                runtime_state.has_value()
                    ? BuildDiskRuntimeStatePayloadItem(*runtime_state)
                    : json(nullptr)}});
    }
    if (request.method == "POST") {
      const auto authenticated = context.Authenticate(request);
      if (!authenticated.has_value()) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "invalid or missing host session"}});
      }
      auto host = *authenticated;
      const json body = context.ParseEncryptedBody(
          request, &host, "disk-runtime-state/upsert");
      const auto runtime_state = ParseDiskRuntimeStatePayload(body);
      if (runtime_state.disk_name.empty() || runtime_state.node_name.empty()) {
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message",
                  "missing required fields 'disk_name' and 'node_name'"}});
      }
      if (host.node_name != runtime_state.node_name) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "node mismatch for disk runtime state"}});
      }
      context.store().UpsertDiskRuntimeState(runtime_state);
      return context.EncryptedResponse(
          &host,
          "disk-runtime-state/upsert",
          json{{"service", "naim-controller"},
               {"updated", true},
               {"disk_name", runtime_state.disk_name}});
    }
    return context.Json(405, json{{"status", "method_not_allowed"}});
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleDiskRuntimeStateLoad(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "disk-runtime-state/load");
    const std::string disk_name = body.value("disk_name", std::string{});
    const std::string node_name = body.value("node_name", std::string{});
    if (disk_name.empty() || node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing disk_name or node_name"}});
    }
    if (host.node_name != node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for disk runtime load"}});
    }
    const auto runtime_state =
        context.store().LoadDiskRuntimeState(disk_name, node_name);
    return context.EncryptedResponse(
        &host,
        "disk-runtime-state/load",
        json{
            {"service", "naim-controller"},
            {"runtime_state",
             runtime_state.has_value()
                 ? BuildDiskRuntimeStatePayloadItem(*runtime_state)
                 : json(nullptr)},
        });
  } catch (const std::exception& error) {
    return support_.build_failure_response(request, error);
  }
}

HttpResponse HostdHttpService::HandleTrainingUploadExchange(
    const std::string& db_path, const HttpRequest& request) const {
  if (request.method != "POST")
    return support_.build_json_response(405, {{"message", "Use POST for an upload exchange."}}, {});
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated)
      return context.Json(403, {{"message", "Invalid or missing storage node session."}});
    auto host = *authenticated;
    if (!json::parse(request.body).value("encrypted", false))
      return context.Json(403, {{"message", "Upload exchanges require an encrypted host session."}});
    const auto body = context.ParseEncryptedBody(request, &host, "training-uploads/exchange");
    naim::controller::TrainingUploads uploads(context.store(), db_path);
    return context.EncryptedResponse(&host, "training-uploads/exchange", uploads.Exchange(host.node_name, body));
  } catch (const json::exception&) {
    return support_.build_json_response(422, {{"message", "Complete the required upload exchange fields."}}, {});
  } catch (const std::out_of_range&) {
    return support_.build_json_response(404, {{"message", "Upload not found for this node."}}, {});
  } catch (const std::invalid_argument& error) {
    return support_.build_json_response(422, {{"message", error.what()}}, {});
  } catch (const std::logic_error& error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  } catch (const std::exception& error) {
    return support_.build_json_response(500, {{"message", error.what()}}, {});
  }
}

HttpResponse HostdHttpService::HandleControllerCheckExchange(
    const std::string &db_path, const HttpRequest &request) const {
  if (request.method != "POST")
    return support_.build_json_response(405, {{"message", "Use POST for a controller input exchange."}}, {});
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated || !json::parse(request.body).value("encrypted", false))
      return context.Json(403, {{"message", "Use an encrypted worker session."}});
    auto host = *authenticated;
    const auto body = context.ParseEncryptedBody(request, &host, "controller-checks/exchange");
    const auto result = naim::controller::TrainingControllerChecks(db_path, "")
                            .WorkerInputs(host.node_name, body.at("assignment_id"), body);
    context.store().RenewHostAssignmentLease(body.at("assignment_id"));
    return context.EncryptedResponse(&host, "controller-checks/exchange", result);
  } catch (const std::exception &error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  }
}

HttpResponse HostdHttpService::HandleTrainingBudgetExchange(
    const std::string &db_path, const HttpRequest &request) const {
  if (request.method != "POST")
    return support_.build_json_response(
        405, {{"message", "Use POST for a GPU lease exchange."}}, {});
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated)
      return context.Json(403,
                          {{"message", "Invalid or missing worker session."}});
    auto host = *authenticated;
    if (!json::parse(request.body).value("encrypted", false))
      return context.Json(
          403, {{"message", "GPU leases require an encrypted host session."}});
    const auto body =
        context.ParseEncryptedBody(request, &host, "training-budget/exchange");
    return context.Answer(
        &host,
        "training-budget/exchange",
        naim::controller::TrainingBudgetExchange(db_path, context.store())
            .Exchange(host.node_name, body));
  } catch (const naim::controller::TrainingBudgetConflict &error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  } catch (const json::exception &) {
    return support_.build_json_response(
        422, {{"message", "Complete the GPU lease exchange fields."}}, {});
  } catch (const std::out_of_range &) {
    return support_.build_json_response(
        404, {{"message", "Training GPU lease not found."}}, {});
  } catch (const std::invalid_argument &error) {
    return support_.build_json_response(422, {{"message", error.what()}}, {});
  } catch (const std::logic_error &error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500, {{"message", error.what()}}, {});
  }
}

}  // namespace naim::controller
