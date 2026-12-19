#include "naim/api/plane/plane_http_service.h"

#include <algorithm>
#include <chrono>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/api/http/route_actions.h"
#include "naim/api/knowledge/knowledge_vault_http_reply.h"
#include "naim/api/office/plane_office_http_service.h"
#include "naim/api/plane/plane_desired_state_update_handler.h"
#include "naim/control/browsing/plane_browsing_service.h"
#include "naim/control/infra/controller_local_node.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/office/plane_reflection_service.h"
#include "naim/control/office/vault_reflection_knowledge_transport.h"
#include "naim/control/plane/plane_approval_guard.h"
#include "naim/control/plane/plane_schema.h"
#include "naim/control/plane/plane_start_refused.h"
#include "naim/control/plane/plane_state_lock.h"
#include "naim/control/plane/plane_template.h"
#include "naim/control/skills/plane_skill_catalog_service.h"
#include "naim/control/skills/plane_skills_service.h"
#include "naim/control/voice/plane_voice_service.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

using naim::controller::RoutedRequest;
using nlohmann::json;

namespace {

std::string NormalizeControllerTargetHost(const naim::PublishedPort &port) {
  if (port.host_ip.empty() || port.host_ip == "0.0.0.0") {
    return "127.0.0.1";
  }
  return port.host_ip;
}

bool IsControllerLocalNode(const std::string &node_name) {
  return naim::controller::IsControllerLocalNodeName(node_name);
}

bool IsLoopbackTargetHost(const std::string &host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

std::optional<std::string> VoiceListenerPathAndQuery(
    const std::string& path, const HttpRequest& request) {
  if (request.query_params.empty()) return path;
  static const std::set<std::string> paths{
      "/transcribe", "/v1/transcribe", "/api/asr/transcribe",
      "/transcribe/pcm", "/v1/transcribe/pcm"};
  static const std::set<std::string> fields{
      "sample_rate", "channels", "language", "preferred_language", "initial_prompt", "asr_prompt",
      "temperature", "beam_size", "best_of", "condition_on_previous_text", "no_context",
      "no_speech_threshold", "log_prob_threshold", "entropy_threshold", "suppress_blank",
      "max_len", "split_on_word", "speech_hints"};
  if (!paths.contains(path)) return std::nullopt;
  std::string target = path;
  bool first = true;
  for (const auto& [key, value] : request.query_params) {
    if (!fields.contains(key)) return std::nullopt;
    target += first ? "?" : "&";
    first = false;
    target += naim::controller::ControllerHttpServerSupport::UrlEncode(key) + "=" +
              naim::controller::ControllerHttpServerSupport::UrlEncode(value);
  }
  return target;
}

std::string NormalizeAppPathSuffix(const std::string &path_suffix) {
  if (path_suffix.empty() || path_suffix == "/") {
    return "/health";
  }
  if (path_suffix.front() == '/') {
    return path_suffix;
  }
  return "/" + path_suffix;
}

json BuildHeaderArray(
    const std::vector<std::pair<std::string, std::string>> &headers) {
  json result = json::array();
  for (const auto &[key, value] : headers) {
    result.push_back(json::array({key, value}));
  }
  return result;
}

std::string EncodeBodyBase64(const std::string &body) {
  if (body.empty()) {
    return "";
  }
  return naim::EncodeBytesBase64(
      std::vector<unsigned char>(body.begin(), body.end()));
}

HttpResponse BuildAppProxyErrorResponse(int status_code,
                                        const std::string &code,
                                        const std::string &message) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.headers["Content-Type"] = response.content_type;
  response.body =
      json{{"status", "error"}, {"code", code}, {"message", message}}.dump();
  return response;
}

HttpResponse ParseAppProxyResponsePayload(const json &progress) {
  if (!progress.is_object() || !progress.contains("response") ||
      !progress.at("response").is_object()) {
    return BuildAppProxyErrorResponse(
        502, "app_runtime_proxy_response_missing",
        "hostd app runtime proxy did not return an upstream response");
  }
  const auto &response_payload = progress.at("response");
  HttpResponse response;
  response.status_code = response_payload.value("status_code", 502);
  response.content_type =
      response_payload.value("content_type", std::string("application/json"));
  response.body = response_payload.value("body", std::string{});
  if (response_payload.contains("headers") &&
      response_payload.at("headers").is_object()) {
    for (const auto &[key, value] : response_payload.at("headers").items()) {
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

const naim::InstanceSpec *
FindAppInstance(const naim::DesiredState &desired_state,
                const std::string &app_name) {
  const auto it = std::find_if(
      desired_state.instances.begin(), desired_state.instances.end(),
      [&](const naim::InstanceSpec &instance) {
        const auto name_it = instance.environment.find("NAIM_APP_NAME");
        return instance.role == naim::InstanceRole::App &&
               name_it != instance.environment.end() &&
               name_it->second == app_name;
      });
  if (it == desired_state.instances.end()) {
    return nullptr;
  }
  return &*it;
}

std::optional<naim::controller::ControllerEndpointTarget>
ResolveAppTarget(const naim::DesiredState &desired_state,
                 const std::string &app_name) {
  const auto *app = FindAppInstance(desired_state, app_name);
  if (app == nullptr) {
    return std::nullopt;
  }
  const auto published = std::find_if(
      app->published_ports.begin(), app->published_ports.end(),
      [](const naim::PublishedPort &port) { return port.host_port > 0; });
  if (published == app->published_ports.end()) {
    return std::nullopt;
  }
  naim::controller::ControllerEndpointTarget target;
  target.host = NormalizeControllerTargetHost(*published);
  target.port = published->host_port;
  target.raw = "http://" + target.host + ":" + std::to_string(target.port);
  target.node_name = app->node_name;
  if (!IsControllerLocalNode(target.node_name) &&
      IsLoopbackTargetHost(target.host)) {
    target.route_via_hostd_proxy = true;
    target.route_mode = "hostd-runtime-proxy";
  }
  return target;
}

HttpResponse SendPlaneAppRequest(
    const std::string &db_path, const std::string &plane_name,
    const std::string &app_name,
    const naim::controller::ControllerEndpointTarget &target,
    const std::string &method, const std::string &path, const std::string &body,
    const std::vector<std::pair<std::string, std::string>> &headers) {
  if (!target.route_via_hostd_proxy) {
    return SendControllerHttpRequest(target, method, path, body, headers);
  }
  if (db_path.empty() || target.node_name.empty()) {
    return BuildAppProxyErrorResponse(502, "app_runtime_proxy_route_missing",
                                      "app runtime target requires hostd proxy "
                                      "routing but has no node binding");
  }
  if (!IsLoopbackTargetHost(target.host)) {
    return BuildAppProxyErrorResponse(
        502, "app_runtime_proxy_target_rejected",
        "hostd app runtime proxy only accepts node-local loopback targets");
  }

  naim::ControllerStore store(db_path);
  store.Initialize();
  const std::string request_id =
      "app-" + app_name + "-" + plane_name + "-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count());
  const std::string proxy_plane_name = "runtime-http-proxy:app:" + plane_name +
                                       ":" + app_name + ":" + request_id;

  naim::HostAssignment assignment;
  assignment.node_name = target.node_name;
  assignment.plane_name = proxy_plane_name;
  assignment.desired_generation = 0;
  assignment.max_attempts = 1;
  assignment.assignment_type = "runtime-http-proxy";
  assignment.desired_state_json =
      json{
          {"target_host", target.host},
          {"target_port", target.port},
          {"method", method},
          {"path", path},
          {"body_base64", EncodeBodyBase64(body)},
          {"headers", BuildHeaderArray(headers)},
          {"request_id", request_id},
          {"policy", "app"},
      }
          .dump();
  assignment.artifacts_root = "";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "proxy app runtime HTTP request";
  store.EnqueueHostAssignments({assignment},
                               "superseded app runtime proxy request");

  const auto assignments = store.LoadHostAssignments(
      target.node_name, std::nullopt, proxy_plane_name);
  if (assignments.empty()) {
    return BuildAppProxyErrorResponse(
        500, "app_runtime_proxy_queue_failed",
        "failed to queue hostd app runtime proxy assignment");
  }
  const int assignment_id = assignments.back().id;
  const auto started_at = std::chrono::steady_clock::now();
  while (std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - started_at)
             .count() < 30000) {
    const auto current = store.LoadHostAssignment(assignment_id);
    if (!current.has_value()) {
      return BuildAppProxyErrorResponse(
          500, "app_runtime_proxy_assignment_missing",
          "hostd app runtime proxy assignment disappeared");
    }
    if (current->status == naim::HostAssignmentStatus::Applied) {
      const auto progress = json::parse(current->progress_json, nullptr, false);
      const auto response = ParseAppProxyResponsePayload(progress);
      store.CompactCompletedProxyAssignmentPayload(assignment_id);
      return response;
    }
    if (current->status == naim::HostAssignmentStatus::Failed) {
      store.CompactCompletedProxyAssignmentPayload(assignment_id);
      return BuildAppProxyErrorResponse(
          502, "app_runtime_proxy_failed",
          current->status_message.empty()
              ? "hostd app runtime proxy request failed"
              : current->status_message);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  store.AbandonProxyAssignment(assignment_id, "superseded after app runtime proxy timeout");
  return BuildAppProxyErrorResponse(
      504, "app_runtime_proxy_timeout",
      "timed out waiting for hostd app runtime proxy response");
}

} // namespace

PlaneHttpService::PlaneHttpService(
    PlaneHttpSupport support,
    naim::controller::PlaneSkillCatalogService plane_skill_catalog_service)
    : support_(std::move(support)),
      plane_skill_catalog_service_(std::move(plane_skill_catalog_service)) {}

std::optional<HttpResponse>
PlaneHttpService::HandleRequest(const std::string &db_path,
                                const std::string &default_artifacts_root,
                                const RoutedRequest &request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"planes.state", &PlaneHttpService::ReadState},
      {"system.dashboard", &PlaneHttpService::ReadDashboard},
      {"planes.list", &PlaneHttpService::ListPlanes},
      {"planes.create", &PlaneHttpService::CreatePlane},
      {"planes.get", &PlaneHttpService::ReadPlane},
      {"planes.replace", &PlaneHttpService::ReplacePlane},
      {"planes.update", &PlaneHttpService::PatchPlane},
      {"planes.delete", &PlaneHttpService::DeletePlane},
      {"planes.read", &PlaneHttpService::ReadPlaneDashboard},
      {"planes.start", &PlaneHttpService::StartPlane},
      {"planes.stop", &PlaneHttpService::StopPlane},
      {"planes.restart", &PlaneHttpService::RestartPlane},
      {"planes.validate", &PlaneHttpService::ValidatePlane},
      {"planes.schema", &PlaneHttpService::ReadPlaneSchema},
      {"planes.template", &PlaneHttpService::ReadPlaneTemplate},
      {"office.policy.allow.add", &PlaneHttpService::AddOfficeAllowRule},
      {"office.workorder.update", &PlaneHttpService::UpdateOfficeWorkOrder},
      {"planes.skills.list", &PlaneHttpService::HandleSkills},
      {"planes.skills.package", &PlaneHttpService::HandleSkills},
      {"planes.skills.read", &PlaneHttpService::HandleSkills},
      {"planes.skills.attach", &PlaneHttpService::HandleSkills},
      {"planes.skills.update", &PlaneHttpService::HandleSkills},
      {"planes.skills.detach", &PlaneHttpService::HandleSkills},
      {"office.stream", &PlaneHttpService::HandleOffice},
      {"office.forward", &PlaneHttpService::HandleOffice},
      {"browsing.forward", &PlaneHttpService::HandleWebGateway},
      {"voice.listener.forward", &PlaneHttpService::HandleVoiceListener},
      {"voice.maker.forward", &PlaneHttpService::HandleVoiceMaker},
      {"apps.forward", &PlaneHttpService::HandleApp},
      {"knowledge.plane.forward", &PlaneHttpService::HandleKnowledgeVault},
  };
  // The reflection tools have their own answer to a wrong method.
  static const naim::controller::RouteActions<Action> reflection{
      {"runtime-callback.reflection", &PlaneHttpService::HandleReflection},
  };
  const auto *action = actions.Find(request);
  if (action == nullptr) {
    action = reflection.FindPath(request);
  }
  if (action != nullptr) {
    return (this->**action)(db_path, default_artifacts_root, request);
  }
  if (actions.HasPath(request)) {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  return std::nullopt;
}

HttpResponse PlaneHttpService::ListPlanes(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  try {
    if (support_.plane_registry_service() == nullptr) {
      throw std::runtime_error("plane registry service is not configured");
    }
    return support_.build_json_response(
        200, support_.plane_registry_service()->BuildPlanesPayload(db_path),
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::CreatePlane(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  try {
    const json body = support_.parse_json_request_body(request);
    const auto parsed_request = request_parser_.ParseUpsertRequestBody(body);
    if (request.mcp_identity) {
      naim::controller::PlaneApprovalGuard::Check(db_path,
                                                  parsed_request.desired_state_payload);
    }
    const std::string artifacts_root = support_.resolve_artifacts_root(
        body.contains("artifacts_root") && body["artifacts_root"].is_string()
            ? std::optional<std::string>(
                  body["artifacts_root"].get<std::string>())
            : support_.find_query_string(request, "artifacts_root"),
        default_artifacts_root);
    return support_.build_json_response(
        200,
        support_.build_controller_action_payload(
            support_.upsert_plane_state_action(
                db_path, parsed_request.desired_state_payload.dump(2),
                artifacts_root, std::nullopt, parsed_request.source_label,
                parsed_request.expected_generation)),
        {});
  } catch (const naim::PlaneGenerationConflict &conflict) {
    return support_.build_json_response(
        PlaneGenerationConflictReply::kStatus,
        PlaneGenerationConflictReply::Payload(conflict), {});
  } catch (const std::invalid_argument &error) {
    return support_.build_json_response(400,
                                        json{{"status", "bad_request"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleReflection(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  if (request.method != "POST") {
    return naim::controller::KnowledgeVaultHttpReply::Payload(
        405, {{"error", "method_not_allowed"}});
  }
  const naim::controller::VaultReflectionKnowledgeTransport knowledge;
  return naim::controller::KnowledgeVaultHttpReply::Of(
      naim::controller::PlaneReflectionService(knowledge).Handle(
          db_path, routed.Argument("id"),
          json::parse(request.body, nullptr, false)));
}

HttpResponse PlaneHttpService::HandleOffice(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  return naim::controller::PlaneOfficeHttpService::Handle(
      db_path, routed.Argument("id"), routed.http(),
      naim::controller::PlaneOfficeHttpService::PathSuffix(routed));
}

std::optional<naim::PlaneRecord> PlaneHttpService::FindPlane(const std::string &db_path,
                                                             const std::string &plane_name) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  return store.LoadPlane(plane_name);
}

HttpResponse PlaneHttpService::PlaneNotFound(const std::string &plane_name) const {
  return support_.build_json_response(
      404, json{{"status", "not_found"}, {"message", "plane '" + plane_name + "' not found"}}, {});
}

HttpResponse PlaneHttpService::StartPlane(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  try {
    if (!FindPlane(db_path, plane_name).has_value()) {
      return PlaneNotFound(plane_name);
    }
    return support_.build_json_response(
        200,
        support_.build_controller_action_payload(
            support_.start_plane_action(db_path, plane_name)),
        {});
  } catch (const std::invalid_argument &error) {
    return support_.build_json_response(400,
                                        json{{"status", "bad_request"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::StopPlane(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  try {
    if (!FindPlane(db_path, plane_name).has_value()) {
      return PlaneNotFound(plane_name);
    }
    return support_.build_json_response(
        200,
        support_.build_controller_action_payload(
            support_.stop_plane_action(db_path, plane_name)),
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::RestartPlane(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const std::string &plane_name = routed.Argument("id");
  const auto answer = [&](int status, const json &payload) {
    return support_.build_json_response(status, payload, {});
  };
  try {
    const auto plane = FindPlane(db_path, plane_name);
    if (!plane.has_value()) {
      return PlaneNotFound(plane_name);
    }
    if (plane->state == "deleting") {
      return answer(409, json{{"status", "plane_deleting"},
                              {"message", "The plane is in deletion."}});
    }
    return answer(200, support_.build_controller_action_payload(
                           support_.restart_plane_action(db_path, plane_name)));
  } catch (const naim::controller::PlaneStartRefused &error) {
    return answer(409, json{{"status", "start_refused"},
                            {"message", std::string("The plane is stopped. It cannot start: ") +
                                            error.what()},
                            {"plane_state", "stopped"}});
  } catch (const std::exception &error) {
    return answer(500, json{{"status", "internal_error"}, {"message", error.what()}});
  }
}

HttpResponse PlaneHttpService::ReadPlaneSchema(
    const std::string &, const std::string &, const RoutedRequest &) const {
  return support_.build_json_response(
      200, json{{"schema", naim::controller::PlaneSchema::Document()}}, {});
}

void PlaneHttpService::SetModelLibrary(ModelLibraryItemsFn model_library_items) {
  model_library_items_ = std::move(model_library_items);
}

HttpResponse PlaneHttpService::ReadPlaneTemplate(
    const std::string &db_path, const std::string &, const RoutedRequest &routed) const {
  const auto refused = [&](int status, const std::string &code, const std::string &message) {
    return support_.build_json_response(
        status, json{{"status", code}, {"message", message}}, {});
  };
  const auto &request = routed.http();
  const naim::controller::PlaneTemplate::Selection selection{
      .plane_name = support_.find_query_string(request, "plane_name"),
      .node = support_.find_query_string(request, "node"),
      .model = support_.find_query_string(request, "model"),
      .additional_model = support_.find_query_string(request, "additional_model"),
      .voice_listener_model = support_.find_query_string(request, "voice_listener_model"),
      .voice_maker_model = support_.find_query_string(request, "voice_maker_model")};
  try {
    const json library = selection.HasModel() ? model_library_items_(db_path) : json::array();
    return support_.build_json_response(
        200,
        naim::controller::PlaneTemplate::Build(routed.Argument("mode"), selection, library), {});
  } catch (const std::out_of_range &error) {
    return refused(404, "not_found", error.what());
  } catch (const std::invalid_argument &error) {
    return refused(400, "bad_request", error.what());
  } catch (const std::exception &error) {
    return refused(500, "internal_error", error.what());
  }
}

// The answer is 200 also for a plane that the controller does not accept: the
// check itself was successful.
HttpResponse PlaneHttpService::ValidatePlane(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  const auto answer = [&](int status, const json &payload) {
    return support_.build_json_response(status, payload, {});
  };
  const auto refused = [&](const std::exception &error) {
    return answer(400, json{{"status", "bad_request"}, {"message", error.what()}});
  };
  std::optional<std::string> plane_name;
  PlaneDesiredStateRequestParser::ParsedUpsertRequest parsed;
  try {
    json body = support_.parse_json_request_body(routed.http());
    if (!body.is_object() || body.contains("patch") + body.contains("desired_state") +
                                     body.contains("desired_state_v2") != 1) {
      throw std::invalid_argument(
          "the body needs one of patch, desired_state_v2 or desired_state");
    }
    if (body.contains("plane_name")) {
      plane_name = body.at("plane_name").get<std::string>();
    }
    if (body.contains("patch")) {
      if (!plane_name.has_value()) {
        throw std::invalid_argument("a patch needs plane_name");
      }
      naim::ControllerStore store(db_path);
      store.Initialize();
      const auto stored = store.LoadDesiredState(*plane_name);
      if (!stored.has_value()) {
        return PlaneNotFound(*plane_name);
      }
      body = request_parser_.BuildPatchedUpsertBody(
          json::parse(naim::SerializeDesiredStateV2Json(*stored)), body, *plane_name);
    }
    parsed = request_parser_.ParseUpsertRequestBody(body);
  } catch (const json::exception &error) {
    return refused(error);
  } catch (const std::invalid_argument &error) {
    return refused(error);
  } catch (const std::exception &error) {
    return answer(500, json{{"status", "internal_error"}, {"message", error.what()}});
  }
  json payload = support_.validate_plane_state(
      db_path, parsed.desired_state_payload.dump(),
      support_.resolve_artifacts_root(std::nullopt, default_artifacts_root),
      plane_name, parsed.source_label);
  payload["status"] = "ok";
  return answer(200, payload);
}

HttpResponse PlaneHttpService::AddOfficeAllowRule(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  return ChangeOffice(db_path, default_artifacts_root, routed,
                      &naim::controller::PlaneOfficeSettingsService::AddAllowRule);
}

HttpResponse PlaneHttpService::UpdateOfficeWorkOrder(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  return ChangeOffice(db_path, default_artifacts_root, routed,
                      &naim::controller::PlaneOfficeSettingsService::UpdateWorkOrder);
}

HttpResponse PlaneHttpService::ChangeOffice(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed, OfficeChange change) const {
  const auto answer = [&](int status, const json &payload) {
    return support_.build_json_response(status, payload, {});
  };
  try {
    const naim::controller::PlaneOfficeSettingsService service(support_.plane_mutation_service());
    const auto result = (service.*change)(
        db_path, routed.Argument("id"),
        support_.resolve_artifacts_root(std::nullopt, default_artifacts_root),
        json::parse(routed.http().body, nullptr, false));
    return answer(naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload);
  } catch (const std::exception &error) {
    return answer(500, json{{"status", "internal_error"}, {"message", error.what()}});
  }
}

HttpResponse PlaneHttpService::ReadPlaneDashboard(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  try {
    if (support_.dashboard_service() == nullptr) {
      throw std::runtime_error("dashboard service is not configured");
    }
    return support_.build_json_response(
        200,
        support_.dashboard_service()->BuildPayload(
            db_path,
            support_.find_query_int(request, "stale_after")
                .value_or(support_.default_stale_after_seconds()),
            plane_name),
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleSkills(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  static const naim::controller::RouteList<SkillsAction> actions{
      {"planes.skills.list", SkillsAction::kList},
      {"planes.skills.package", SkillsAction::kPackage},
      {"planes.skills.read", SkillsAction::kRead},
      {"planes.skills.attach", SkillsAction::kAttach},
      {"planes.skills.update", SkillsAction::kUpdate},
      {"planes.skills.detach", SkillsAction::kDetach},
  };
  const std::string &plane_name = routed.Argument("id");
  const auto &catalog = plane_skill_catalog_service_;
  const auto ok = [&](const json &payload) {
    return support_.build_json_response(200, payload, {});
  };
  try {
    switch (*actions.Find(routed)) {
    case SkillsAction::kList:
      return ok(catalog.BuildListPayload(db_path, plane_name));
    case SkillsAction::kPackage: {
      HttpResponse response;
      response.status_code = 200;
      response.content_type = "application/json";
      response.body = catalog.LoadPackageBlob(db_path, plane_name,
                                              routed.Argument("sha256"));
      response.headers["Cache-Control"] = "no-store";
      return response;
    }
    case SkillsAction::kRead:
      return ok(catalog.BuildSkillPayload(db_path, plane_name,
                                          routed.Argument("skill_id")));
    case SkillsAction::kAttach:
      return ok(catalog.AttachSkill(db_path, plane_name,
                                    routed.Argument("skill_id"),
                                    default_artifacts_root));
    case SkillsAction::kUpdate:
      return ok(catalog.UpdateBinding(
          db_path, plane_name, routed.Argument("skill_id"),
          support_.parse_json_request_body(request), default_artifacts_root));
    case SkillsAction::kDetach:
      return ok(catalog.DetachSkill(db_path, plane_name,
                                    routed.Argument("skill_id"),
                                    default_artifacts_root));
    }
    throw std::logic_error("unknown skills action");
  } catch (const std::invalid_argument &error) {
    return support_.build_json_response(400,
                                        json{{"status", "bad_request"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  } catch (const naim::controller::PlaneSkillCatalogService::NotFound &error) {
    // No such plane, skill or package, or a skill that is not attached.
    return support_.build_json_response(404,
                                        json{{"status", "not_found"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  } catch (const std::runtime_error &error) {
    return support_.build_json_response(409,
                                        json{{"status", "conflict"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleWebGateway(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  const std::string &path_suffix = routed.Argument("path");
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "plane '" + plane_name + "' not found"},
               {"path", request.path}},
          {});
    }
    const auto plane = store.LoadPlane(plane_name);
    const std::optional<std::string> plane_state =
        plane.has_value() ? std::optional<std::string>(plane->state)
                          : std::nullopt;
    const bool plane_runtime_ready =
        plane.has_value() && plane->state == "running";
    std::optional<std::string> webgateway_plane_state = plane_state;
    const naim::controller::PlaneBrowsingService browsing_service;
    if (path_suffix.empty() || path_suffix == "/" ||
        path_suffix == "/status") {
      if (request.method != "GET") {
        return support_.build_json_response(
            405, json{{"status", "method_not_allowed"}}, {});
      }
      return support_.build_json_response(
          200,
          browsing_service.BuildStatusPayload(db_path, *desired_state,
                                              webgateway_plane_state),
          {});
    }
    if (!plane_runtime_ready) {
      return support_.build_json_response(
          409,
          json{{"status", "error"},
               {"message", "webgateway plane runtime is not ready"},
               {"error",
                {{"code", "webgateway_plane_not_ready"},
                 {"message", "webgateway plane runtime is not ready"}}},
               {"path", request.path}},
          {});
    }

    std::string error_code;
    std::string error_message;
    const auto proxied = browsing_service.ProxyPlaneBrowsingRequest(
        db_path, *desired_state, request.method, path_suffix, request.body,
        &error_code, &error_message);
    if (!proxied.has_value()) {
      const int status_code =
          error_code == "webgateway_disabled" ? 409 : 503;
      return support_.build_json_response(
          status_code,
          json{
              {"status", "error"},
              {"message", error_message},
              {"error", {{"code", error_code}, {"message", error_message}}},
              {"path", request.path}},
          {});
    }
    return *proxied;
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleVoiceListener(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  const std::string &path_suffix = routed.Argument("path");
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "plane '" + plane_name + "' not found"},
               {"path", request.path}},
          {});
    }
    const auto plane = store.LoadPlane(plane_name);
    const std::optional<std::string> plane_state =
        plane.has_value() ? std::optional<std::string>(plane->state)
                          : std::nullopt;
    const bool plane_runtime_ready =
        plane.has_value() && plane->state == "running";
    std::optional<std::string> voice_plane_state = plane_state;
    const naim::controller::PlaneVoiceService voice_service;
    if (path_suffix.empty() || path_suffix == "/" ||
        path_suffix == "/status") {
      if (request.method != "GET") {
        return support_.build_json_response(
            405, json{{"status", "method_not_allowed"}}, {});
      }
      return support_.build_json_response(
          200,
          voice_service.BuildStatusPayload(db_path, *desired_state,
                                           voice_plane_state),
          {});
    }
    if (!plane_runtime_ready) {
      return support_.build_json_response(
          409,
          json{{"status", "error"},
               {"message", "voice listener plane runtime is not ready"},
               {"error",
                {{"code", "voice_listener_plane_not_ready"},
                 {"message", "voice listener plane runtime is not ready"}}},
               {"path", request.path}},
          {});
    }

    const auto upstream_path = VoiceListenerPathAndQuery(path_suffix, request);
    const auto encoding = naim::controller::ControllerHttpServerSupport::FindHeaderString(
        request, "X-Maglev-Pcm-Encoding");
    if (!upstream_path.has_value() || (encoding.has_value() &&
        *encoding != "pcm_s16le" && *encoding != "pcm-s16le" && *encoding != "s16le")) {
      return support_.build_json_response(
          400, json{{"status", "invalid_voice_request"}}, {});
    }
    std::vector<std::pair<std::string, std::string>> upstream_headers;
    if (const auto content_type = naim::controller::ControllerHttpServerSupport::FindHeaderString(
            request, "Content-Type"); content_type.has_value()) {
      upstream_headers.emplace_back("Content-Type", *content_type);
    }
    if (upstream_headers.empty()) {
      upstream_headers.emplace_back("Content-Type",
                                    "application/octet-stream");
    }
    if (encoding.has_value()) upstream_headers.emplace_back("X-Maglev-Pcm-Encoding", *encoding);

    std::string error_code;
    std::string error_message;
    const auto proxied = voice_service.ProxyPlaneVoiceRequest(
        db_path, *desired_state, request.method, *upstream_path, request.body,
        upstream_headers, &error_code, &error_message);
    if (!proxied.has_value()) {
      const int status_code =
          error_code == "voice_listener_disabled" ? 409 : 503;
      return support_.build_json_response(
          status_code,
          json{
              {"status", "error"},
              {"message", error_message},
              {"error", {{"code", error_code}, {"message", error_message}}},
              {"path", request.path}},
          {});
    }
    return *proxied;
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleVoiceMaker(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  const std::string &path_suffix = routed.Argument("path");
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "plane '" + plane_name + "' not found"},
               {"path", request.path}},
          {});
    }
    const auto plane = store.LoadPlane(plane_name);
    const std::optional<std::string> plane_state =
        plane.has_value() ? std::optional<std::string>(plane->state)
                          : std::nullopt;
    const bool plane_runtime_ready =
        plane.has_value() && plane->state == "running";
    const naim::controller::PlaneVoiceMakerService voice_service;
    if (path_suffix.empty() || path_suffix == "/" ||
        path_suffix == "/status") {
      if (request.method != "GET") {
        return support_.build_json_response(
            405, json{{"status", "method_not_allowed"}}, {});
      }
      return support_.build_json_response(
          200,
          voice_service.BuildStatusPayload(db_path, *desired_state,
                                           plane_state),
          {});
    }
    if (!plane_runtime_ready) {
      return support_.build_json_response(
          409,
          json{{"status", "error"},
               {"message", "voice maker plane runtime is not ready"},
               {"error",
                {{"code", "voice_maker_plane_not_ready"},
                 {"message", "voice maker plane runtime is not ready"}}},
               {"path", request.path}},
          {});
    }

    std::vector<std::pair<std::string, std::string>> upstream_headers;
    for (const auto &[key, value] : request.headers) {
      if (key == "content-type" || key == "Content-Type") {
        upstream_headers.emplace_back("Content-Type", value);
      }
    }
    if (upstream_headers.empty()) {
      upstream_headers.emplace_back("Content-Type", "application/json");
    }

    std::string error_code;
    std::string error_message;
    const auto proxied = voice_service.ProxyPlaneVoiceMakerRequest(
        db_path, *desired_state, request.method, path_suffix, request.body,
        upstream_headers, &error_code, &error_message);
    if (!proxied.has_value()) {
      const int status_code =
          error_code == "voice_maker_disabled" ? 409 : 503;
      return support_.build_json_response(
          status_code,
          json{
              {"status", "error"},
              {"message", error_message},
              {"error", {{"code", error_code}, {"message", error_message}}},
              {"path", request.path}},
          {});
    }
    return *proxied;
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleApp(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  const std::string &app_name = routed.Argument("app_id");
  const std::string &path_suffix = routed.Argument("path");
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "plane '" + plane_name + "' not found"},
               {"path", request.path}},
          {});
    }
    const auto plane = store.LoadPlane(plane_name);
    if (!plane.has_value() || plane->state != "running") {
      return support_.build_json_response(
          409,
          json{{"status", "error"},
               {"message", "app plane runtime is not ready"},
               {"error",
                {{"code", "app_plane_not_ready"},
                 {"message", "app plane runtime is not ready"}}},
               {"path", request.path}},
          {});
    }
    const auto target = ResolveAppTarget(*desired_state, app_name);
    if (!target.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message",
                "app '" + app_name + "' runtime target is not available"},
               {"path", request.path}},
          {});
    }
    std::vector<std::pair<std::string, std::string>> upstream_headers;
    for (const auto &[key, value] : request.headers) {
      if (key == "content-type" || key == "Content-Type") {
        upstream_headers.emplace_back("Content-Type", value);
      }
    }
    if (upstream_headers.empty()) {
      upstream_headers.emplace_back("Content-Type", "application/json");
    }
    return SendPlaneAppRequest(db_path, plane_name, app_name, *target,
                               request.method,
                               NormalizeAppPathSuffix(path_suffix),
                               request.body, upstream_headers);
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::HandleKnowledgeVault(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "plane '" + plane_name + "' not found"},
               {"path", request.path}},
          {});
    }
    if (const auto proxied = support_.handle_plane_knowledge_vault_request(
            db_path, routed, plane_name);
        proxied.has_value()) {
      return *proxied;
    }
    return support_.build_json_response(
        404,
        json{{"status", "not_found"},
             {"message", "plane knowledge vault route not found"},
             {"path", request.path}},
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::DeletePlane(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  try {
    return support_.build_json_response(
        200,
        support_.build_controller_action_payload(
            support_.delete_plane_action(db_path, plane_name)),
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::ApplyDesiredState(
    const std::string &db_path, const std::string &default_artifacts_root,
    const std::string &plane_name, const HttpRequest &request) const {
  const auto apply_desired_state = [&](const json& body, const auto& parsed_request) {
    const std::string artifacts_root = support_.resolve_artifacts_root(
        body.contains("artifacts_root") && body["artifacts_root"].is_string()
            ? std::optional<std::string>(body["artifacts_root"].get<std::string>())
            : support_.find_query_string(request, "artifacts_root"),
        default_artifacts_root);
    json payload = support_.build_controller_action_payload(
        support_.upsert_plane_state_action(
            db_path, parsed_request.desired_state_payload.dump(2),
            artifacts_root, plane_name, parsed_request.source_label,
            parsed_request.expected_generation));
    payload["restart_required"] =
        naim::controller::PlaneMutationService::RestartRequired(db_path, plane_name);
    return payload;
  };
  const auto update_response = [&](int status, const json& payload) {
    return support_.build_json_response(status, payload, {});
  };
  return HandlePlaneDesiredStateUpdate(request, apply_desired_state,
                                       update_response);
}

HttpResponse PlaneHttpService::ReplacePlane(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  return ApplyDesiredState(db_path, default_artifacts_root,
                           routed.Argument("id"), routed.http());
}

// PATCH applies a JSON merge patch (RFC 7386) in body.patch to the current
// desired_state_v2. Fields that a client cannot read back, such as
// credentials in app environment values, stay as they are.
HttpResponse PlaneHttpService::PatchPlane(
    const std::string &db_path, const std::string &default_artifacts_root,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  const auto update_response = [&](int status, const json& payload) {
    return support_.build_json_response(status, payload, {});
  };
  HttpRequest replacement = request;
  const naim::controller::PlaneStateLock lock(db_path, plane_name);
  try {
    if (support_.controller_state_service() == nullptr) {
      throw std::runtime_error("controller state service is not configured");
    }
    const json current = support_.controller_state_service()
                             ->BuildPayload(db_path, plane_name)
                             .value("desired_state_v2", json());
    if (!current.is_object()) {
      return update_response(
          404, json{{"status", "not_found"}, {"message", "plane not found"}});
    }
    const json body =
        request.body.empty() ? json::object() : json::parse(request.body);
    replacement.method = "PUT";
    const json patched = PlaneDesiredStateRequestParser{}.BuildPatchedUpsertBody(
        current, body, plane_name);
    if (request.mcp_identity) {
      naim::controller::PlaneApprovalGuard::Check(db_path, patched.at("desired_state_v2"));
    }
    replacement.body = patched.dump();
  } catch (const json::exception& error) {
    return update_response(
        400, json{{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::invalid_argument& error) {
    return update_response(
        400, json{{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::exception& error) {
    return update_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}});
  }
  return ApplyDesiredState(db_path, default_artifacts_root, plane_name,
                           replacement);
}

HttpResponse PlaneHttpService::ReadPlane(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  const std::string &plane_name = routed.Argument("id");
  try {
    if (support_.controller_state_service() == nullptr) {
      throw std::runtime_error("controller state service is not configured");
    }
    const json payload =
        support_.controller_state_service()->BuildPayload(db_path, plane_name);
    const auto &planes = payload.at("planes");
    if (std::none_of(planes.begin(), planes.end(), [&](const json &plane) {
          return plane.at("name") == plane_name;
        })) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "plane '" + plane_name + "' not found"},
               {"path", request.path}},
          {});
    }
    return support_.build_json_response(200, payload, {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::ReadState(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  try {
    if (support_.controller_state_service() == nullptr) {
      throw std::runtime_error("controller state service is not configured");
    }
    return support_.build_json_response(
        200,
        support_.controller_state_service()->BuildPayload(db_path,
                                                          std::nullopt),
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse PlaneHttpService::ReadDashboard(
    const std::string &db_path, const std::string &,
    const RoutedRequest &routed) const {
  const auto &request = routed.http();
  try {
    if (support_.dashboard_service() == nullptr) {
      throw std::runtime_error("dashboard service is not configured");
    }
    return support_.build_json_response(
        200,
        support_.dashboard_service()->BuildPayload(
            db_path,
            support_.find_query_int(request, "stale_after")
                .value_or(support_.default_stale_after_seconds()),
            support_.find_query_string(request, "plane")),
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}
