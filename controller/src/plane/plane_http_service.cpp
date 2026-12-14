#include "plane/plane_http_service.h"

#include <algorithm>
#include <chrono>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "browsing/plane_browsing_service.h"
#include "http/controller_http_server_support.h"
#include "infra/controller_local_node.h"
#include "plane/plane_desired_state_update_handler.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "office/plane_office_service.h"
#include "office/plane_reflection_service.h"
#include "office/vault_reflection_knowledge_transport.h"
#include "skills/plane_skill_catalog_service.h"
#include "skills/plane_skill_egress_grant_service.h"
#include "skills/plane_skills_service.h"
#include "voice/plane_voice_service.h"

using nlohmann::json;

namespace {

bool StartsWithPathPrefix(const std::string &path, const std::string &prefix) {
  return path.rfind(prefix, 0) == 0;
}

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
                                const HttpRequest &request) const {
  if (request.path == "/api/v1/planes") {
    return HandlePlanesCollection(db_path, default_artifacts_root, request);
  }
  if (request.path == "/api/v1/state") {
    return HandleControllerState(db_path, request);
  }

  if (request.path == "/api/v1/dashboard") {
    return HandleDashboard(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/planes/")) {
    if (request.path.find("/interaction/") != std::string::npos ||
        request.path.find("/subjects/") != std::string::npos ||
        request.path.find("/skill-authoring/") != std::string::npos) {
      return std::nullopt;
    }
    return HandlePlanePath(db_path, default_artifacts_root, request);
  }
  return std::nullopt;
}

HttpResponse PlaneHttpService::HandlePlanesCollection(
    const std::string &db_path, const std::string &default_artifacts_root,
    const HttpRequest &request) const {
  if (request.method == "GET") {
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
  if (request.method == "POST") {
    try {
      const json body = support_.parse_json_request_body(request);
      const auto parsed_request = request_parser_.ParseUpsertRequestBody(body);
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
                  artifacts_root, std::nullopt, parsed_request.source_label)),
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
  return support_.build_json_response(
      405, json{{"status", "method_not_allowed"}}, {});
}

HttpResponse
PlaneHttpService::HandlePlanePath(const std::string &db_path,
                                  const std::string &default_artifacts_root,
                                  const HttpRequest &request) const {
  const std::string remainder =
      request.path.substr(std::string("/api/v1/planes/").size());
  if (remainder.empty()) {
    return support_.build_json_response(404, json{{"status", "not_found"}}, {});
  }

  // The reflection tools of the office of the plane. The router accepts only
  // the office of the plane on this route.
  const std::string reflection_marker = "/reflection";
  if (const auto reflection_pos = remainder.find('/');
      reflection_pos != std::string::npos && reflection_pos > 0 &&
      remainder.substr(reflection_pos) == reflection_marker) {
    const naim::controller::VaultReflectionKnowledgeTransport knowledge;
    return naim::controller::PlaneReflectionService(knowledge).Handle(
        db_path, remainder.substr(0, reflection_pos), request);
  }

  const std::string office_marker = "/office";
  if (const auto office_pos = remainder.find(office_marker);
      office_pos != std::string::npos && office_pos > 0 &&
      remainder.find('/') == office_pos &&
      (office_pos + office_marker.size() == remainder.size() ||
       remainder.at(office_pos + office_marker.size()) == '/')) {
    return naim::controller::PlaneOfficeService().Proxy(
        db_path, remainder.substr(0, office_pos), request,
        remainder.substr(office_pos + office_marker.size()));
  }

  const auto start_pos = remainder.find("/start");
  if (start_pos != std::string::npos &&
      start_pos + std::string("/start").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string plane_name = remainder.substr(0, start_pos);
    try {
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

  const auto stop_pos = remainder.find("/stop");
  if (stop_pos != std::string::npos &&
      stop_pos + std::string("/stop").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string plane_name = remainder.substr(0, stop_pos);
    try {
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

  const auto dashboard_pos = remainder.find("/dashboard");
  if (dashboard_pos != std::string::npos &&
      dashboard_pos + std::string("/dashboard").size() == remainder.size()) {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string plane_name = remainder.substr(0, dashboard_pos);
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

  const auto skills_pos = remainder.find("/skills");
  if (skills_pos != std::string::npos) {
    const bool skills_suffix_valid =
        skills_pos + std::string("/skills").size() == remainder.size() ||
        remainder.at(skills_pos + std::string("/skills").size()) == '/';
    if (skills_suffix_valid) {
      const std::string plane_name = remainder.substr(0, skills_pos);
      const std::string path_suffix =
          remainder.substr(skills_pos + std::string("/skills").size());
      try {
        if (path_suffix.empty() || path_suffix == "/") {
          if (request.method == "GET") {
            return support_.build_json_response(
                200,
                plane_skill_catalog_service_.BuildListPayload(db_path,
                                                              plane_name),
                {});
          }
        } else {
          const std::string normalized_suffix =
              path_suffix.front() == '/' ? path_suffix.substr(1) : path_suffix;
          constexpr std::string_view kPackagesPrefix = "packages/";
          if (normalized_suffix.starts_with(kPackagesPrefix)) {
            const std::string sha256 =
                normalized_suffix.substr(kPackagesPrefix.size());
            if (request.method != "GET") {
              return support_.build_json_response(
                  405, json{{"status", "method_not_allowed"}}, {});
            }
            HttpResponse response;
            response.status_code = 200;
            response.content_type = "application/json";
            response.body = plane_skill_catalog_service_.LoadPackageBlob(
                db_path, plane_name, sha256);
            response.headers["Cache-Control"] = "no-store";
            return response;
          }
          // <skill>/egress-grants and <skill>/egress-grants/<grant id>.
          constexpr std::string_view kGrants = "/egress-grants";
          if (const auto at = normalized_suffix.find(kGrants);
              at != std::string::npos && at > 0) {
            const std::string skill_id = normalized_suffix.substr(0, at);
            const std::string rest = normalized_suffix.substr(at + kGrants.size());
            const naim::controller::PlaneSkillEgressGrantService grants;
            if (skill_id.find('/') == std::string::npos) {
              if (rest.empty() && request.method == "GET") {
                return support_.build_json_response(
                    200, grants.List(db_path, plane_name, skill_id), {});
              }
              if (rest.empty() && request.method == "POST") {
                return support_.build_json_response(
                    200,
                    grants.Add(db_path, plane_name, skill_id,
                               support_.parse_json_request_body(request)),
                    {});
              }
              if (rest.size() == 65 && rest.front() == '/' &&
                  request.method == "DELETE") {
                return support_.build_json_response(
                    200, grants.Revoke(db_path, plane_name, skill_id, rest.substr(1)),
                    {});
              }
            }
            return support_.build_json_response(
                405, json{{"status", "method_not_allowed"}}, {});
          }
          constexpr std::string_view kAttachSuffix = "/attach";
          if (normalized_suffix.ends_with(kAttachSuffix)) {
            const std::string skill_id = normalized_suffix.substr(
                0, normalized_suffix.size() - kAttachSuffix.size());
            if (!skill_id.empty() && skill_id.find('/') == std::string::npos &&
                request.method == "POST") {
              return support_.build_json_response(
                  200,
                  plane_skill_catalog_service_.AttachSkill(
                      db_path, plane_name, skill_id, default_artifacts_root),
                  {});
            }
          }
          const std::string skill_id = normalized_suffix;
          if (!skill_id.empty() && skill_id.find('/') == std::string::npos) {
            if (request.method == "GET") {
              return support_.build_json_response(
                  200,
                  plane_skill_catalog_service_.BuildSkillPayload(
                      db_path, plane_name, skill_id),
                  {});
            }
            if (request.method == "PATCH") {
              return support_.build_json_response(
                  200,
                  plane_skill_catalog_service_.UpdateBinding(
                      db_path, plane_name, skill_id,
                      support_.parse_json_request_body(request),
                      default_artifacts_root),
                  {});
            }
            if (request.method == "DELETE") {
              return support_.build_json_response(
                  200,
                  plane_skill_catalog_service_.DetachSkill(
                      db_path, plane_name, skill_id, default_artifacts_root),
                  {});
            }
          }
        }
        return support_.build_json_response(
            405, json{{"status", "method_not_allowed"}}, {});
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
  }

  const auto webgateway_pos = remainder.find("/webgateway");
  if (webgateway_pos != std::string::npos) {
    const bool webgateway_suffix_valid =
        webgateway_pos + std::string("/webgateway").size() ==
            remainder.size() ||
        remainder.at(webgateway_pos + std::string("/webgateway").size()) == '/';
    if (webgateway_suffix_valid) {
      const std::string plane_name = remainder.substr(0, webgateway_pos);
      const std::string path_suffix =
          remainder.substr(webgateway_pos + std::string("/webgateway").size());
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
  }

  const auto voice_listener_pos = remainder.find("/voice-listener");
  if (voice_listener_pos != std::string::npos) {
    const bool voice_listener_suffix_valid =
        voice_listener_pos + std::string("/voice-listener").size() ==
            remainder.size() ||
        remainder.at(voice_listener_pos +
                     std::string("/voice-listener").size()) == '/';
    if (voice_listener_suffix_valid) {
      const std::string plane_name = remainder.substr(0, voice_listener_pos);
      const std::string path_suffix = remainder.substr(
          voice_listener_pos + std::string("/voice-listener").size());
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
  }

  const auto voice_maker_pos = remainder.find("/voice-maker");
  if (voice_maker_pos != std::string::npos) {
    const bool voice_maker_suffix_valid =
        voice_maker_pos + std::string("/voice-maker").size() ==
            remainder.size() ||
        remainder.at(voice_maker_pos + std::string("/voice-maker").size()) ==
            '/';
    if (voice_maker_suffix_valid) {
      const std::string plane_name = remainder.substr(0, voice_maker_pos);
      const std::string path_suffix = remainder.substr(
          voice_maker_pos + std::string("/voice-maker").size());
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
  }

  const auto apps_pos = remainder.find("/apps");
  if (apps_pos != std::string::npos) {
    const bool apps_suffix_valid =
        apps_pos + std::string("/apps").size() == remainder.size() ||
        remainder.at(apps_pos + std::string("/apps").size()) == '/';
    if (apps_suffix_valid) {
      const std::string plane_name = remainder.substr(0, apps_pos);
      std::string app_and_suffix =
          remainder.substr(apps_pos + std::string("/apps").size());
      if (!app_and_suffix.empty() && app_and_suffix.front() == '/') {
        app_and_suffix.erase(app_and_suffix.begin());
      }
      const auto slash = app_and_suffix.find('/');
      const std::string app_name = slash == std::string::npos
                                       ? app_and_suffix
                                       : app_and_suffix.substr(0, slash);
      const std::string path_suffix = slash == std::string::npos
                                          ? std::string{}
                                          : app_and_suffix.substr(slash);
      if (app_name.empty()) {
        return support_.build_json_response(
            400,
            json{{"status", "bad_request"},
                 {"message", "app name is required"},
                 {"path", request.path}},
            {});
      }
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
  }

  const auto knowledge_vault_pos = remainder.find("/knowledge-vault");
  if (knowledge_vault_pos != std::string::npos) {
    const bool knowledge_vault_suffix_valid =
        knowledge_vault_pos + std::string("/knowledge-vault").size() ==
            remainder.size() ||
        remainder.at(knowledge_vault_pos +
                     std::string("/knowledge-vault").size()) == '/';
    if (knowledge_vault_suffix_valid) {
      const std::string plane_name = remainder.substr(0, knowledge_vault_pos);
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
                db_path, request, plane_name);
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
  }

  if (request.method == "DELETE" && remainder.find('/') == std::string::npos) {
    try {
      return support_.build_json_response(
          200,
          support_.build_controller_action_payload(
              support_.delete_plane_action(db_path, remainder)),
          {});
    } catch (const std::exception &error) {
      return support_.build_json_response(500,
                                          json{{"status", "internal_error"},
                                               {"message", error.what()},
                                               {"path", request.path}},
                                          {});
    }
  }

  const auto apply_desired_state = [&](const json& body, const auto& parsed_request) {
    const std::string artifacts_root = support_.resolve_artifacts_root(
        body.contains("artifacts_root") && body["artifacts_root"].is_string()
            ? std::optional<std::string>(body["artifacts_root"].get<std::string>())
            : support_.find_query_string(request, "artifacts_root"),
        default_artifacts_root);
    return support_.build_controller_action_payload(
        support_.upsert_plane_state_action(
            db_path, parsed_request.desired_state_payload.dump(2),
            artifacts_root, remainder, parsed_request.source_label));
  };
  const auto update_response = [&](int status, const json& payload) {
    return support_.build_json_response(status, payload, {});
  };

  if (request.method == "PUT" && remainder.find('/') == std::string::npos) {
    return HandlePlaneDesiredStateUpdate(request, apply_desired_state,
                                         update_response);
  }

  // PATCH applies a JSON merge patch (RFC 7386) in body.patch to the current
  // desired_state_v2. Fields that a client cannot read back, such as
  // credentials in app environment values, stay as they are.
  if (request.method == "PATCH" && remainder.find('/') == std::string::npos) {
    HttpRequest replacement = request;
    try {
      if (support_.controller_state_service() == nullptr) {
        throw std::runtime_error("controller state service is not configured");
      }
      const json current = support_.controller_state_service()
                               ->BuildPayload(db_path, remainder)
                               .value("desired_state_v2", json());
      if (!current.is_object()) {
        return update_response(
            404, json{{"status", "not_found"}, {"message", "plane not found"}});
      }
      const json body =
          request.body.empty() ? json::object() : json::parse(request.body);
      replacement.method = "PUT";
      replacement.body = PlaneDesiredStateRequestParser{}
                             .BuildPatchedUpsertBody(current, body, remainder)
                             .dump();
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
    return HandlePlaneDesiredStateUpdate(replacement, apply_desired_state,
                                         update_response);
  }

  if (request.method == "GET" && remainder.find('/') == std::string::npos) {
    try {
      if (support_.controller_state_service() == nullptr) {
        throw std::runtime_error("controller state service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.controller_state_service()->BuildPayload(db_path, remainder),
          {});
    } catch (const std::exception &error) {
      return support_.build_json_response(500,
                                          json{{"status", "internal_error"},
                                               {"message", error.what()},
                                               {"path", request.path}},
                                          {});
    }
  }

  if (remainder.find('/') != std::string::npos) {
    return support_.build_json_response(404, json{{"status", "not_found"}}, {});
  }
  return support_.build_json_response(
      405, json{{"status", "method_not_allowed"}}, {});
}

HttpResponse
PlaneHttpService::HandleControllerState(const std::string &db_path,
                                        const HttpRequest &request) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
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

HttpResponse
PlaneHttpService::HandleDashboard(const std::string &db_path,
                                  const HttpRequest &request) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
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
