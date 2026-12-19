#include "naim/api/http/controller_http_router.h"
#include "naim/api/mcp/mcp_http.h"
#include "naim/api/notifications/email_http.h"
#include "naim/http/controller_http_transport.h"

#include "naim/api/http/controller_listener_policy.h"
#include "naim/control/auth/controller_route_scopes.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <ctime>
#include <iostream>
#include <limits>
#include <string_view>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/interaction/managed_operations_http_service.h"
#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/api/office/plane_office_http_service.h"
#include "naim/api/office/plane_office_stream_request.h"
#include "naim/api/office/plane_office_stream_server.h"
#include "naim/api/skills/plane_skill_call_http_service.h"
#include "naim/api/skills/plane_skill_egress_grant_http_service.h"
#include "naim/control/infra/controller_action.h"
#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/control/interaction/interaction_dispatch_identity.h"
#include "naim/control/interaction/interaction_request_contract_support.h"
#include "naim/control/interaction/interaction_request_identity_support.h"
#include "naim/control/interaction/interaction_response_features.h"
#include "naim/control/interaction/interaction_service.h"
#include "naim/control/interaction/managed_inference_policy.h"
#include "naim/control/interaction/provided_context_policy.h"
#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/control/office/plane_office_call_turn.h"
#include "naim/control/office/plane_office_service.h"
#include "naim/control/office/plane_office_transport.h"
#include "naim/control/skills/skill_authoring_service.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_network_manager.h"
#include "naim/http/http_request_reader.h"
#include "naim/knowledge/client_sync_access_codec.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_model_members.h"
#include "naim/state/plane_runtime_token.h"
#include "naim/state/sqlite_store.h"

using nlohmann::json;

namespace naim::controller {
namespace {

std::string LowercaseCopy(const std::string &value) {
  std::string lowered;
  lowered.reserve(value.size());
  for (unsigned char ch : value) {
    lowered.push_back(static_cast<char>(std::tolower(ch)));
  }
  return lowered;
}

std::string InteractionSubjectId(const HttpRequest &request) {
  const auto found = request.headers.find("x-naim-subject-id");
  return found == request.headers.end() ? std::string{} : found->second;
}

bool HasServiceScope(naim::ControllerStore& store,
                     const naim::AuthSessionRecord& session,
                     std::string_view required_scope) {
  if (session.session_kind != "service") return false;
  const auto account = store.LoadServiceAccountById(session.principal_id);
  if (!account.has_value()) return false;
  const auto scopes = json::parse(account->scopes_json, nullptr, false);
  return scopes.is_array() &&
         std::find(scopes.begin(), scopes.end(), required_scope) != scopes.end();
}

bool IsKnowledgeVaultControlRequest(const std::string& path) {
  return path == "/api/v1/knowledge-vault/status" ||
         path == "/api/v1/knowledge-vault/candidates" ||
         path == "/api/v1/knowledge-vault/elect" ||
         path == "/api/v1/knowledge-vault/apply" ||
         path == "/api/v1/knowledge-vault/attach" ||
         path == "/api/v1/knowledge-vault/stop";
}

std::optional<int> FindQueryInt(const HttpRequest &request,
                                const std::string &key) {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return std::stoi(it->second);
}

bool StartsWithPlanesApiPath(const std::string &path) {
  return ControllerHttpServerSupport::StartsWithPath(path, "/api/v1/planes/");
}

constexpr const char *kPlaneCredentialMessage =
    "plane API requires a browser session or an access key with plane:access";

std::optional<std::string>
ExtractPlaneFeatureRequestName(const std::string &path,
                               const std::string &feature_suffix) {
  if (!StartsWithPlanesApiPath(path)) {
    return std::nullopt;
  }
  const std::string remainder =
      path.substr(std::string("/api/v1/planes/").size());
  const auto feature_pos = remainder.find(feature_suffix);
  if (feature_pos == std::string::npos) {
    return std::nullopt;
  }
  const std::size_t suffix_end = feature_pos + feature_suffix.size();
  if (suffix_end < remainder.size() && remainder.at(suffix_end) != '/') {
    return std::nullopt;
  }
  if (feature_pos == 0) {
    return std::nullopt;
  }
  return remainder.substr(0, feature_pos);
}

bool IsPlaneInteractionRequest(const std::string &path) {
  return StartsWithPlanesApiPath(path) &&
         (path.find("/interaction/") != std::string::npos ||
          path.find("/subjects/") != std::string::npos ||
          path.find("/skill-authoring/") != std::string::npos);
}

bool IsPlaneSkillsRequest(const std::string &path) {
  return ExtractPlaneFeatureRequestName(path, "/skills").has_value();
}

bool IsPlaneBrowsingRequest(const std::string &path) {
  return ExtractPlaneFeatureRequestName(path, "/webgateway").has_value();
}

bool IsPlaneVoiceRequest(const std::string &path) {
  return ExtractPlaneFeatureRequestName(path, "/voice-listener").has_value();
}

bool IsPlaneVoiceMakerRequest(const std::string &path) {
  return ExtractPlaneFeatureRequestName(path, "/voice-maker").has_value();
}

bool IsPlaneOfficeRequest(const std::string &path) {
  return ExtractPlaneFeatureRequestName(path, "/office").has_value();
}

// The reflection tools of the office of a plane: only the exact route
// /api/v1/planes/<plane>/reflection.
bool IsPlaneReflectionRequest(const std::string &path) {
  const auto plane = ExtractPlaneFeatureRequestName(path, "/reflection");
  return plane.has_value() && plane->find('/') == std::string::npos &&
         path.ends_with("/reflection");
}

bool IsPlaneAppRequest(const std::string &path) {
  return ExtractPlaneFeatureRequestName(path, "/apps").has_value();
}

bool IsMaglevMeshRequest(const std::string &path) {
  return ControllerHttpServerSupport::StartsWithPath(path, "/api/v1/maglev/");
}

// The plane skill catalog and the package blobs of its skills: the reads of
// the skills runtime replica.
bool IsPlaneSkillsSyncRequest(const std::string &path,
                              const std::string &plane_name) {
  const std::string root = "/api/v1/planes/" + plane_name + "/skills";
  if (path == root || path == root + "/") {
    return true;
  }
  const std::string packages = root + "/packages/";
  if (!path.starts_with(packages)) {
    return false;
  }
  const std::string sha256 = path.substr(packages.size());
  return sha256.size() == 64 &&
         std::all_of(sha256.begin(), sha256.end(), [](char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

// The skills replica of the plane proves itself with the plane runtime token.
// The X-Naim-Plane-Runtime-* headers only name the replica.
bool IsTrustedPlaneRuntimeSkillsSyncRequest(
    const HttpRequest &request, const std::string &plane_name,
    const naim::DesiredState &desired_state,
    const std::optional<std::string> &plane_runtime_token) {
  if (request.method != "GET" ||
      !IsPlaneSkillsSyncRequest(request.path, plane_name) ||
      !desired_state.skills.has_value() || !desired_state.skills->enabled ||
      !plane_runtime_token.has_value()) {
    return false;
  }
  const auto authorization = ControllerHttpServerSupport::FindHeaderString(
      request, "authorization");
  const std::string_view bearer = "Bearer ";
  if (!authorization.has_value() || !authorization->starts_with(bearer) ||
      !naim::PlaneRuntimeTokenMatches(
          std::string_view(*authorization).substr(bearer.size()),
          *plane_runtime_token)) {
    return false;
  }

  const auto role = ControllerHttpServerSupport::FindHeaderString(
      request, "x-naim-plane-runtime-role");
  const auto header_plane = ControllerHttpServerSupport::FindHeaderString(
      request, "x-naim-plane-runtime-plane");
  const auto instance_name = ControllerHttpServerSupport::FindHeaderString(
      request, "x-naim-plane-runtime-instance");
  const auto node_name = ControllerHttpServerSupport::FindHeaderString(
      request, "x-naim-plane-runtime-node");
  if (!role.has_value() || !header_plane.has_value() ||
      !instance_name.has_value() || !node_name.has_value() ||
      *role != "skills" || *header_plane != plane_name) {
    return false;
  }

  for (const auto &instance : desired_state.instances) {
    if (instance.role == naim::InstanceRole::Skills &&
        instance.plane_name == plane_name && instance.name == *instance_name &&
        instance.node_name == *node_name) {
      return true;
    }
  }
  return false;
}

// Operator routes for node inventory and node credentials. Node agents use
// the other /api/v1/hostd/ routes with their own signed sessions.
bool IsHostdOperatorRequest(const std::string &path) {
  return path == "/api/v1/hostd/hosts" || path == "/api/v1/hostd/peer-links" ||
         ControllerHttpServerSupport::StartsWithPath(path,
                                                     "/api/v1/hostd/hosts/");
}

bool IsReadMethod(const HttpRequest &request) {
  return request.method == "GET" || request.method == "HEAD";
}

int InteractionErrorStatusCode(const InteractionValidationError &error) {
  if (error.code == "model_mismatch" || error.code == "skills_disabled" ||
      error.code == "skills_not_ready" || error.code == "session_conflict" ||
      error.code == "session_plane_mismatch") {
    return 409;
  }
  if (error.code == "session_not_found") {
    return 404;
  }
  if (error.code == "session_delta_invalid") {
    return 422;
  }
  if (error.code == "session_restore_failed") {
    return 500;
  }
  return 400;
}

} // namespace

bool ControllerHttpRouter::IsKnowledgeVaultRequest(const std::string &path) {
  if (path == "/api/v1/knowledge-vault/status" ||
      ControllerHttpServerSupport::StartsWithPath(path,
                                                  "/api/v1/knowledge-vault/")) {
    return true;
  }
  constexpr std::string_view kPlanePrefix = "/api/v1/planes/";
  constexpr std::string_view kPlaneKnowledgeSegment = "/knowledge-vault";
  if (!ControllerHttpServerSupport::StartsWithPath(path,
                                                   std::string(kPlanePrefix))) {
    return false;
  }
  const auto segment =
      path.find(std::string(kPlaneKnowledgeSegment), kPlanePrefix.size());
  if (segment == std::string::npos) {
    return false;
  }
  const auto end = segment + kPlaneKnowledgeSegment.size();
  return end == path.size() || path[end] == '/';
}

ControllerHttpRouter::ControllerHttpRouter(
    std::string db_path, std::string default_artifacts_root,
    std::optional<std::filesystem::path> ui_root,
    bool webgateway_routes_enabled, AuthSupportService &auth_support,
    InteractionHttpService &interaction_service,
    ControllerHealthService &health_service,
    std::vector<std::unique_ptr<IControllerHttpRouteHandler>> pre_auth_handlers,
    std::vector<std::unique_ptr<IControllerHttpRouteHandler>>
        post_auth_handlers,
    Deps deps)
    : db_path_(std::move(db_path)),
      default_artifacts_root_(std::move(default_artifacts_root)),
      ui_root_(std::move(ui_root)),
      webgateway_routes_enabled_(webgateway_routes_enabled),
      auth_support_(auth_support), interaction_service_(interaction_service),
      health_service_(health_service),
      pre_auth_handlers_(std::move(pre_auth_handlers)),
      post_auth_handlers_(std::move(post_auth_handlers)),
      deps_(std::move(deps)) {}

HttpResponse ControllerHttpRouter::HandlePlaneInteractionRequest(
    const HttpRequest &request) const {
  const InteractionContractResponder interaction_responder;
  const InteractionRequestContractSupport request_contract_support;
  const InteractionRequestIdentitySupport request_identity_support;
  const std::string remainder =
      request.path.substr(std::string("/api/v1/planes/").size());
  if (remainder.empty()) {
    return deps_.build_json_response(404, json{{"status", "not_found"}}, {});
  }

  const auto interaction_status_pos = remainder.find("/interaction/status");
  if (interaction_status_pos != std::string::npos &&
      interaction_status_pos + std::string("/interaction/status").size() ==
          remainder.size()) {
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name = remainder.substr(0, interaction_status_pos);
    const auto build_standalone_error =
        [&](int status_code, const std::string &code,
            const std::string &message, bool retryable,
            const std::optional<std::string> &reason = std::nullopt,
            const std::optional<std::string> &served_model_name = std::nullopt,
            const std::optional<std::string> &active_model_id = std::nullopt,
            const json &details = json::object()) {
          return deps_.build_json_response(
              status_code,
              interaction_responder.BuildStandaloneErrorPayload(
                  request_id, code, message, retryable, plane_name, reason,
                  served_model_name, active_model_id, details),
              request_contract_support.BuildInteractionResponseHeaders(
                  request_id));
        };
    if (request.method != "GET") {
      return build_standalone_error(
          405, "method_not_allowed",
          "interaction status endpoint accepts GET only", false);
    }
    try {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      if (!auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), plane_name)
               .has_value()) {
        return build_standalone_error(401, "unauthorized",
                                      kPlaneCredentialMessage, false);
      }
      PlaneInteractionResolution resolution =
          interaction_service_.ResolvePlane(db_path_, plane_name);
      json payload = resolution.status_payload;
      bool all_managed_ready = ManagedInferencePolicy{}.IsRuntimeReady(resolution);
      if (!resolution.desired_state.model_members_json.empty()) {
        // A multi-model plane is ready when every model is ready.
        json models = json::array({json{
            {"name", naim::kPrimaryPlaneModelName},
            {"plane", plane_name},
            {"served_model_name", payload.value("served_model_name", std::string{})},
            {"ready", payload.value("ready", false)},
            {"managed_inference_ready", all_managed_ready}}});
        for (const auto &entry : json::parse(resolution.desired_state.model_members_json)) {
          const auto member = naim::ModelMemberPlaneName(
              plane_name, entry.at("name").get<std::string>());
          json model{{"name", entry.at("name")}, {"plane", member}};
          try {
            const auto member_resolution =
                interaction_service_.ResolvePlane(db_path_, member);
            const bool member_ready = ManagedInferencePolicy{}.IsRuntimeReady(member_resolution);
            model["served_model_name"] =
                member_resolution.status_payload.value("served_model_name", std::string{});
            model["ready"] = member_resolution.status_payload.value("ready", false);
            model["managed_inference_ready"] = member_ready;
            all_managed_ready = all_managed_ready && member_ready;
            payload["ready"] = payload.value("ready", false) && model["ready"].get<bool>();
          } catch (const std::exception &) {
            model["ready"] = false;
            model["managed_inference_ready"] = false;
            all_managed_ready = false;
            payload["ready"] = false;
          }
          models.push_back(std::move(model));
        }
        payload["models"] = std::move(models);
      }
      payload["managed_inference_ready"] = all_managed_ready;
      payload["request_id"] = request_id;
      payload["naim"] =
          request_contract_support.BuildInteractionContractMetadata(resolution,
                                                                    request_id);
      return deps_.build_json_response(
          200, payload,
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    } catch (const ControllerTransportError &error) {
      return build_standalone_error(503, "plane_transport_unavailable",
                                    error.what(), true);
    } catch (const std::exception &error) {
      return build_standalone_error(404, "plane_not_found", error.what(),
                                    false);
    }
  }

  const auto interaction_models_pos = remainder.find("/interaction/models");
  if (interaction_models_pos != std::string::npos &&
      interaction_models_pos + std::string("/interaction/models").size() ==
          remainder.size()) {
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name = remainder.substr(0, interaction_models_pos);
    const auto build_standalone_error =
        [&](int status_code, const std::string &code,
            const std::string &message, bool retryable,
            const std::optional<std::string> &reason = std::nullopt,
            const std::optional<std::string> &served_model_name = std::nullopt,
            const std::optional<std::string> &active_model_id = std::nullopt,
            const json &details = json::object()) {
          return deps_.build_json_response(
              status_code,
              interaction_responder.BuildStandaloneErrorPayload(
                  request_id, code, message, retryable, plane_name, reason,
                  served_model_name, active_model_id, details),
              request_contract_support.BuildInteractionResponseHeaders(
                  request_id));
        };
    if (request.method != "GET") {
      return build_standalone_error(
          405, "method_not_allowed",
          "interaction models endpoint accepts GET only", false);
    }
    try {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      if (!auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), plane_name)
               .has_value()) {
        return build_standalone_error(401, "unauthorized",
                                      kPlaneCredentialMessage, false);
      }
      const PlaneInteractionResolution resolution =
          interaction_service_.ResolvePlane(db_path_, plane_name);
      auto response = interaction_service_.ProxyJson(resolution, request_id, "GET",
                                                     "/v1/models");
      if (resolution.desired_state.model_members_json.empty() ||
          response.status_code != 200) {
        return response;
      }
      // A multi-model plane lists the models of all its member planes.
      auto models = json::parse(response.body, nullptr, false);
      if (!models.is_object() || !models.contains("data") || !models.at("data").is_array()) {
        return response;
      }
      for (const auto &entry : json::parse(resolution.desired_state.model_members_json)) {
        const auto member_response = interaction_service_.ProxyJson(
            interaction_service_.ResolvePlane(
                db_path_, naim::ModelMemberPlaneName(plane_name,
                                                     entry.at("name").get<std::string>())),
            request_id, "GET", "/v1/models");
        const auto member_models = json::parse(member_response.body, nullptr, false);
        if (member_response.status_code == 200 && member_models.is_object() &&
            member_models.contains("data") && member_models.at("data").is_array()) {
          for (const auto &model : member_models.at("data"))
            models["data"].push_back(model);
        }
      }
      response.body = models.dump();
      return response;
    } catch (const ControllerTransportError &error) {
      return build_standalone_error(503, "plane_transport_unavailable",
                                    error.what(), true);
    } catch (const std::exception &error) {
      return build_standalone_error(404, "plane_not_found", error.what(),
                                    false);
    }
  }

  const auto interaction_chat_pos =
      remainder.find("/interaction/chat/completions");
  const auto subject_memory_pos = remainder.find("/subjects/memory");
  if (subject_memory_pos != std::string::npos &&
      (subject_memory_pos + std::string("/subjects/memory").size() ==
           remainder.size() ||
       remainder.substr(subject_memory_pos) == "/subjects/memory/search")) {
    const std::string plane_name = remainder.substr(0, subject_memory_pos);
    const bool searching = remainder.ends_with("/memory/search");
    const auto respond = [&](int status, const std::string& code) {
      return deps_.build_json_response(status, json{{"status", code}}, {});
    };
    if (InteractionSubjectId(request).empty()) return respond(400, "subject_id_required");
    try {
      const auto resolution = interaction_service_.ResolvePlane(db_path_, plane_name);
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto authenticated = auth_support_.AuthenticatePlaneRequest(
          store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) return respond(401, "unauthorized");
      const auto principal = ResolveInteractionSubjectPrincipal(
          store, authenticated, plane_name, InteractionSubjectId(request));
      if (!principal.has_value()) return respond(403, "subject_scope_forbidden");
      const bool writing = request.method == "POST" && !searching;
      const bool deleting = request.method == "DELETE";
      const std::string_view required_scope = writing ? "knowledge:write" :
          deleting ? "knowledge:delete" : "knowledge:read";
      if (!HasServiceScope(store, authenticated->second, required_scope)) {
        return respond(403, "knowledge_scope_forbidden");
      }
      if (searching && request.method != "POST") return respond(405, "method_not_allowed");
      if (!searching && request.method != "GET" && !writing && !deleting) {
        return respond(405, "method_not_allowed");
      }
      const json payload = request.body.empty()
          ? json::object() : json::parse(request.body, nullptr, false);
      if (!payload.is_object()) return respond(400, "invalid_body");
      std::string key;
      if (!searching) {
        if (request.method == "GET") {
          const auto it = request.query_params.find("key");
          if (it != request.query_params.end()) key = it->second;
        } else if (payload.contains("key") && payload.at("key").is_string()) {
          key = payload.at("key").get<std::string>();
        }
        if ((key.empty() && request.method != "GET") || key.size() > 128 ||
            std::any_of(key.begin(), key.end(), [](unsigned char ch) {
              return ch < 0x20 || ch == 0x7f;
            })) return respond(400, "invalid_key");
      }
      const std::string id_prefix = "subject-memory-" +
          naim::ComputeSha256Hex(plane_name + ":" + principal->owner_kind).substr(0, 32) + "-";
      const bool listing = !searching && request.method == "GET" && key.empty();
      if (listing) {
        const auto limit_it = request.query_params.find("limit");
        int limit = 50;
        if (limit_it != request.query_params.end()) {
          try {
            std::size_t used = 0;
            limit = std::stoi(limit_it->second, &used);
            if (used != limit_it->second.size()) return respond(400, "invalid_limit");
          }
          catch (const std::exception&) { return respond(400, "invalid_limit"); }
          if (limit < 1 || limit > 100) return respond(400, "invalid_limit");
        }
        const auto cursor_it = request.query_params.find("cursor");
        const std::string cursor = cursor_it == request.query_params.end()
            ? std::string{} : cursor_it->second;
        if (!cursor.empty() &&
            (!cursor.starts_with(id_prefix) || cursor.size() != id_prefix.size() + 64 ||
             !std::all_of(cursor.begin() + id_prefix.size(), cursor.end(),
                 [](unsigned char ch) { return std::isxdigit(ch) != 0; }))) {
          return respond(400, "invalid_cursor");
        }
        KnowledgeVaultRequest upstream;
        upstream.service_id = resolution.desired_state.knowledge.has_value()
            ? resolution.desired_state.knowledge->service_id : std::string{};
        upstream.content_type = "application/json";
        upstream.method = "POST";
        upstream.body = json{{"plane_id", plane_name}, {"list_all", true},
                             {"scope_ids", json::array({principal->owner_kind})},
                             {"start_after", "blocks:" + (cursor.empty() ? id_prefix : cursor)},
                             {"limit", limit}}.dump();
        auto response = KnowledgeVaultService{}.ProxyOwnerRequest(
            db_path_, upstream, "/v1/search", 10000, {principal->owner_kind});
        if (response.status_code != 200) return response;
        const auto result = json::parse(response.body, nullptr, false);
        if (!result.is_object() || !result.value("results", json::array()).is_array()) {
          return respond(502, "invalid_knowledge_response");
        }
        json entries = json::array();
        for (const auto& item : result.at("results")) {
          if (!item.is_object()) continue;
          const auto id = item.value("block_id", std::string{});
          if (!id.starts_with(id_prefix)) continue;
          if (item.value("mode", std::string{}) == "redacted" ||
              item.value("scope_ids", json::array()) !=
                  json::array({principal->owner_kind})) continue;
          entries.push_back(json{{"key", item.value("title", std::string{})},
                                 {"version_id", item.value("version_id", std::string{})},
                                 {"summary", item.value("summary", std::string{})}});
        }
        const auto raw_cursor = result.value("next_cursor", std::string{});
        const bool complete = result.value("complete", true) ||
            !raw_cursor.starts_with("blocks:" + id_prefix);
        const auto next_cursor = complete ? std::string{} :
            raw_cursor.substr(std::string("blocks:").size());
        return deps_.build_json_response(200,
            json{{"entries", entries}, {"next_cursor", next_cursor},
                 {"complete", complete}}, {});
      }
      const std::string block_id = id_prefix + naim::ComputeSha256Hex(key);
      KnowledgeVaultRequest upstream;
      upstream.service_id = resolution.desired_state.knowledge.has_value()
          ? resolution.desired_state.knowledge->service_id : std::string{};
      upstream.content_type = "application/json";
      std::string upstream_path;
      if (searching) {
        if (!payload.contains("query") || !payload.at("query").is_string()) {
          return respond(400, "invalid_query");
        }
        const std::string query = payload.at("query").get<std::string>();
        if (query.empty() || query.size() > 256) return respond(400, "invalid_query");
        upstream.method = "POST";
        upstream_path = "/v1/search";
        upstream.body = json{{"plane_id", plane_name}, {"query", query},
                             {"scope_ids", json::array({principal->owner_kind})},
                             {"limit", 100}}.dump();
      } else if (writing) {
        if (!payload.contains("value") || payload.at("value").dump().size() > 65536) {
          return respond(400, "invalid_value");
        }
        if (payload.contains("source") && !payload.at("source").is_string()) {
          return respond(400, "invalid_source");
        }
        const auto source = payload.value("source", std::string{});
        if (source.size() > 256 || std::any_of(source.begin(), source.end(),
            [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; })) {
          return respond(400, "invalid_source");
        }
        if (payload.contains("confidence") && !payload.at("confidence").is_number()) {
          return respond(400, "invalid_confidence");
        }
        const auto confidence = payload.value("confidence", 1.0);
        if (
            confidence < 0.0 || confidence > 1.0) return respond(400, "invalid_confidence");
        const auto expiry = payload.value("expires_at_epoch_ms", json(0));
        const bool valid_expiry = expiry.is_number_unsigned()
            ? expiry.get<std::uint64_t>() <=
                  static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
            : expiry.is_number_integer() && expiry.get<std::int64_t>() >= 0;
        if (!valid_expiry) {
          return respond(400, "invalid_expiry");
        }
        if (payload.contains("expected_version_id") &&
            (!payload.at("expected_version_id").is_string() ||
             payload.at("expected_version_id").get<std::string>().size() > 128)) {
          return respond(400, "invalid_version");
        }
        const auto& value = payload.at("value");
        upstream.method = "POST";
        upstream_path = "/v1/blocks";
        json block = json{{"block_id", block_id}, {"knowledge_id", block_id},
                             {"plane_id", plane_name}, {"type", "subject_memory"},
                             {"title", key},
                             {"body", value.is_string() ? value.get<std::string>() : value.dump()},
                             {"payload", json{{"value", value}, {"source", source},
                                              {"expires_at_epoch_ms", expiry}}},
                             {"confidence", confidence},
                             {"scope_ids", json::array({principal->owner_kind})},
                             {"created_by", authenticated->second.principal_id}};
        if (payload.contains("expected_version_id")) {
          block["expected_version_id"] = payload.at("expected_version_id");
        }
        upstream.body = block.dump();
      } else {
        upstream.method = request.method;
        upstream_path = "/v1/blocks/" + block_id;
        if (deleting) upstream.body = json{{"reason", "subject_memory_deleted"}}.dump();
      }
      auto response = KnowledgeVaultService{}.ProxyOwnerRequest(
          db_path_, upstream, upstream_path, 10000, {principal->owner_kind});
      if (searching && response.status_code == 200) {
        auto result = json::parse(response.body, nullptr, false);
        if (!result.is_object() || !result.contains("results") ||
            !result.at("results").is_array()) {
          return respond(502, "invalid_knowledge_response");
        }
        json matches = json::array();
        for (const auto& item : result.at("results")) {
          if (item.is_object() && item.value("block_id", std::string{}).starts_with(id_prefix) &&
              item.value("mode", std::string{}) != "redacted" &&
              item.value("scope_ids", json::array()) ==
                  json::array({principal->owner_kind})) matches.push_back(item);
        }
        return deps_.build_json_response(200, json{{"results", matches}}, {});
      }
      if (!searching && request.method == "GET" && response.status_code == 200) {
        const auto result = json::parse(response.body, nullptr, false);
        if (!result.is_object() || !result.contains("block") ||
            !result.at("block").is_object() ||
            result.value("status", std::string{}) == "deleted" ||
            result.at("block").value("block_id", std::string{}) != block_id ||
            result.at("block").value("owner_plane_id", std::string{}) != plane_name ||
            result.at("block").value("scope_ids", json::array()) !=
                json::array({principal->owner_kind})) {
          return respond(404, "not_found");
        }
        const auto stored_payload = result.at("block").value("payload", json::object());
        if (!stored_payload.is_object() || !stored_payload.contains("value")) {
          return respond(502, "invalid_knowledge_response");
        }
        const auto expiry = stored_payload.value("expires_at_epoch_ms", json(0));
        if (expiry.is_number_integer() && expiry.get<std::int64_t>() > 0 &&
            expiry.get<std::int64_t>() <= static_cast<std::int64_t>(std::time(nullptr)) * 1000) {
          return respond(404, "not_found");
        }
        return deps_.build_json_response(200,
            json{{"key", key}, {"value", stored_payload.at("value")},
                 {"source", stored_payload.value("source", std::string{})},
                 {"confidence", result.at("block").value("confidence", 1.0)},
                 {"expires_at_epoch_ms", expiry},
                 {"version_id", result.at("block").value("version_id", std::string{})}}, {});
      }
      if (writing && response.status_code == 201) {
        const auto written = json::parse(response.body, nullptr, false);
        if (!written.is_object() || !written.contains("block") ||
            !written.at("block").is_object()) return respond(502, "invalid_knowledge_response");
        return deps_.build_json_response(201,
            json{{"status", "stored"}, {"key", key},
                 {"version_id", written.at("block").value("version_id", std::string{})}}, {});
      }
      if (deleting && response.status_code == 200) {
        return deps_.build_json_response(200, json{{"status", "deleted"}, {"key", key}}, {});
      }
      return response;
    } catch (const std::exception&) {
      return respond(500, "subject_memory_unavailable");
    }
  }
  const auto interaction_subjects_pos = remainder.find("/subjects/resolve");
  if (interaction_subjects_pos != std::string::npos &&
      interaction_subjects_pos + std::string("/subjects/resolve").size() ==
          remainder.size()) {
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name = remainder.substr(0, interaction_subjects_pos);
    const auto build_error = [&](int status, const std::string& code,
                                 const std::string& message) {
      return deps_.build_json_response(
          status, interaction_responder.BuildStandaloneErrorPayload(
              request_id, code, message, false, plane_name),
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    };
    if (request.method != "POST") {
      return build_error(405, "method_not_allowed", "subject binding accepts POST only");
    }
    const auto body = json::parse(request.body, nullptr, false);
    if (!body.is_object() || !body.contains("subject_id") ||
        !body.at("subject_id").is_string()) {
      return build_error(400, "invalid_subject", "subject_id is required");
    }
    try {
      const auto resolution = interaction_service_.ResolvePlane(db_path_, plane_name);
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto authenticated = auth_support_.AuthenticatePlaneRequest(
          store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) {
        return build_error(401, "unauthorized", "plane authentication required");
      }
      const auto principal = ResolveInteractionSubjectPrincipal(
          store, authenticated, plane_name, body.at("subject_id").get<std::string>());
      if (!principal.has_value()) {
        return build_error(403, "subject_scope_forbidden",
                           "subject:access scope is required");
      }
      return deps_.build_json_response(
          200, json{{"status", "bound"}, {"subject_handle", principal->owner_kind},
                    {"sync_identity", naim::knowledge::ClientSyncAccessCodec{}.SyncIdentity(
                         {plane_name, principal->owner_kind, {}, false, false, false})},
                    {"plane_name", plane_name}, {"request_id", request_id}},
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    } catch (const std::exception&) {
      return build_error(500, "subject_bind_unavailable", "subject binding unavailable");
    }
  }
  // The routes of client program executors: packages and ctx operations of
  // device calls, and skill runs without a model turn.
  for (const std::string_view marker : {"/interaction/skill-calls/", "/interaction/skill-runs"}) {
    const auto marker_pos = remainder.find(marker);
    if (marker_pos == std::string::npos || marker_pos == 0) continue;
    const std::string plane_name = remainder.substr(0, marker_pos);
    const std::string route = remainder.substr(marker_pos + std::string("/interaction/").size());
    const auto respond_error = [&](int status_code, const std::string &code,
                                   const std::string &message) {
      return deps_.build_json_response(status_code, json{{"error", code}, {"message", message}},
                                       {});
    };
    try {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      if (!store.LoadPlane(plane_name).has_value()) {
        return respond_error(404, "plane_not_found", "plane '" + plane_name + "' not found");
      }
      const auto authenticated =
          auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) {
        return respond_error(401, "unauthorized", kPlaneCredentialMessage);
      }
      const auto principal = ResolveInteractionRequestPrincipal(
          store, authenticated, plane_name, InteractionSubjectId(request));
      if (!principal.has_value()) {
        return respond_error(403, "subject_scope_forbidden",
                             "external subject requires a scoped service account");
      }
      const PlaneSkillCallHttpService skill_calls(
          [this](const std::string &plane, const InteractionRequestContext &context,
                 std::optional<InteractionValidationError> *error) {
            return PlaneTools::Prepare(interaction_service_.ResolvePlane(db_path_, plane), context,
                                       interaction_service_.MakePlaneToolsBackends(), error);
          });
      if (auto response = skill_calls.Handle(plane_name, route, request, principal->owner_kind,
                                             principal->owner_user_id)) {
        return *response;
      }
      return respond_error(404, "not_found", "unknown route");
    } catch (const std::exception &error) {
      // The cause goes to the log, not to the caller.
      std::cerr << "[naim-controller] skill call route: " << error.what() << "\n";
      return respond_error(500, "internal_error", "the skill call route failed");
    }
  }
  // Background skill creation jobs: the owner reads and cancels its jobs; an
  // administrator reads and cancels all jobs of the plane.
  constexpr std::string_view kAuthoringJobs = "/skill-authoring/jobs";
  const auto authoring_jobs_pos = remainder.find(kAuthoringJobs);
  if (authoring_jobs_pos != std::string::npos && authoring_jobs_pos > 0) {
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name = remainder.substr(0, authoring_jobs_pos);
    const std::string rest = remainder.substr(authoring_jobs_pos + kAuthoringJobs.size());
    const auto respond = [&](int status_code, const json &payload) {
      return deps_.build_json_response(
          status_code, payload,
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    };
    const auto build_error = [&](int status_code, const std::string &code,
                                 const std::string &message) {
      return respond(status_code, interaction_responder.BuildStandaloneErrorPayload(
                                      request_id, code, message, false, plane_name));
    };
    std::string job_id;
    bool cancel = false;
    if (!rest.empty()) {
      if (rest.front() != '/') return build_error(404, "not_found", "unknown route");
      job_id = rest.substr(1);
      if (job_id.size() > 7 && job_id.ends_with("/cancel")) {
        job_id.resize(job_id.size() - 7);
        cancel = true;
      }
      if (job_id.empty() || job_id.find('/') != std::string::npos) {
        return build_error(404, "not_found", "unknown route");
      }
    }
    if (request.method != (cancel ? "POST" : "GET")) {
      return build_error(405, "method_not_allowed",
                         cancel ? "job cancel accepts POST only" : "jobs accept GET only");
    }
    try {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      if (!store.LoadPlane(plane_name).has_value()) {
        return build_error(404, "plane_not_found", "plane '" + plane_name + "' not found");
      }
      const auto authenticated =
          auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) {
        return build_error(401, "unauthorized", kPlaneCredentialMessage);
      }
      const bool administrator = authenticated->second.session_kind != "service" &&
                                 authenticated->first.role == "admin";
      const auto principal = ResolveInteractionRequestPrincipal(
          store, authenticated, plane_name, InteractionSubjectId(request));
      if (!principal.has_value()) {
        return build_error(403, "subject_scope_forbidden",
                           "external subject requires a scoped service account");
      }
      // Anonymous callers share one owner and have no jobs.
      if (!administrator && principal->owner_kind == "anonymous") {
        return build_error(403, "owner_required", "skill creation jobs need an owner");
      }
      const auto owns = [&](const naim::SkillAuthoringJobRecord &job) {
        return job.owner_kind == principal->owner_kind &&
               job.owner_user_id == principal->owner_user_id;
      };
      if (job_id.empty()) {
        int limit = 20;
        if (const auto value = request.query_params.find("limit");
            value != request.query_params.end()) {
          limit = std::atoi(value->second.c_str());
          if (limit < 1 || limit > 100) {
            return build_error(400, "invalid_limit", "limit must be 1 to 100");
          }
        }
        json jobs = json::array();
        for (const auto &job : store.LoadSkillAuthoringJobs(
                 plane_name,
                 administrator ? std::nullopt : std::optional<std::string>(principal->owner_kind),
                 principal->owner_user_id, limit)) {
          jobs.push_back(SkillAuthoringJobJson(job));
        }
        return respond(200, json{{"request_id", request_id}, {"plane", plane_name},
                                 {"jobs", std::move(jobs)}});
      }
      const auto job = store.LoadSkillAuthoringJob(job_id);
      if (!job.has_value() || job->plane_name != plane_name ||
          (!administrator && !owns(*job))) {
        return build_error(404, "job_not_found", "skill creation job was not found");
      }
      if (cancel) {
        if (!CancelSkillAuthoringJob(store, job_id)) {
          return build_error(409, "job_finished", "the job has already finished");
        }
      }
      const auto current = store.LoadSkillAuthoringJob(job_id);
      if (!current.has_value()) {
        return build_error(404, "job_not_found", "skill creation job was not found");
      }
      auto payload = SkillAuthoringJobJson(*current);
      payload["request_id"] = request_id;
      return respond(200, payload);
    } catch (const std::exception &error) {
      return build_error(500, "internal_error", error.what());
    }
  }

  const auto interaction_sessions_pos = remainder.find("/interaction/sessions");
  if (interaction_sessions_pos != std::string::npos &&
      interaction_sessions_pos + std::string("/interaction/sessions").size() ==
          remainder.size()) {
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name =
        remainder.substr(0, interaction_sessions_pos);
    const auto build_standalone_error = [&](int status_code,
                                            const std::string &code,
                                            const std::string &message,
                                            bool retryable) {
      return deps_.build_json_response(
          status_code,
          interaction_responder.BuildStandaloneErrorPayload(
              request_id, code, message, retryable, plane_name),
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    };
    if (request.method != "GET") {
      return build_standalone_error(
          405, "method_not_allowed",
          "interaction sessions endpoint accepts GET only", false);
    }
    try {
      const PlaneInteractionResolution resolution =
          interaction_service_.ResolvePlane(db_path_, plane_name);
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto authenticated = auth_support_.AuthenticatePlaneRequest(
          store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) {
        return build_standalone_error(401, "unauthorized",
                                      "authenticated user session is required",
                                      false);
      }
      const auto principal = ResolveInteractionRequestPrincipal(
          store, authenticated, plane_name, InteractionSubjectId(request));
      if (!principal.has_value() ||
          principal->owner_kind.rfind("service_account:", 0) == 0) {
        return build_standalone_error(403, "conversation_owner_required",
                                      "conversation history requires an individual owner", false);
      }
      const json payload =
          InteractionConversationService().BuildSessionsListPayload(
              db_path_, plane_name, *principal);
      json response = payload;
      response["request_id"] = request_id;
      response["naim"] =
          request_contract_support.BuildInteractionContractMetadata(resolution,
                                                                    request_id);
      return deps_.build_json_response(
          200, response,
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    } catch (const ControllerTransportError &error) {
      return build_standalone_error(503, "plane_transport_unavailable",
                                    error.what(), true);
    } catch (const std::exception &error) {
      return build_standalone_error(404, "plane_not_found", error.what(),
                                    false);
    }
  }

  if (interaction_sessions_pos != std::string::npos &&
      interaction_sessions_pos + std::string("/interaction/sessions/").size() <
          remainder.size() &&
      remainder.rfind("/interaction/sessions/", interaction_sessions_pos) ==
          interaction_sessions_pos) {
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name =
        remainder.substr(0, interaction_sessions_pos);
    const std::string session_id =
        remainder.substr(interaction_sessions_pos +
                         std::string("/interaction/sessions/").size());
    const auto build_standalone_error = [&](int status_code,
                                            const std::string &code,
                                            const std::string &message,
                                            bool retryable) {
      return deps_.build_json_response(
          status_code,
          interaction_responder.BuildStandaloneErrorPayload(
              request_id, code, message, retryable, plane_name),
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    };
    if (request.method != "GET" && request.method != "DELETE") {
      return build_standalone_error(
          405, "method_not_allowed",
          "interaction session endpoint accepts GET and DELETE only", false);
    }
    try {
      const PlaneInteractionResolution resolution =
          interaction_service_.ResolvePlane(db_path_, plane_name);
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto authenticated = auth_support_.AuthenticatePlaneRequest(
          store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) {
        return build_standalone_error(401, "unauthorized",
                                      "authenticated user session is required",
                                      false);
      }
      InteractionConversationService conversation_service;
      const auto principal = ResolveInteractionRequestPrincipal(
          store, authenticated, plane_name, InteractionSubjectId(request));
      if (!principal.has_value() ||
          principal->owner_kind.rfind("service_account:", 0) == 0) {
        return build_standalone_error(403, "conversation_owner_required",
                                      "conversation history requires an individual owner", false);
      }
      if (session_id == "search") {
        if (request.method != "GET") {
          return build_standalone_error(405, "method_not_allowed",
                                        "conversation search accepts GET only", false);
        }
        const auto query_it = request.query_params.find("q");
        const std::string query = query_it == request.query_params.end()
                                      ? std::string{} : query_it->second;
        if (query.empty() || query.size() > 256) {
          return build_standalone_error(400, "invalid_query",
                                        "search query must contain 1 to 256 characters", false);
        }
        const auto payload = conversation_service.SearchMessagesPayload(
            db_path_, plane_name, *principal, query, 20);
        json response = payload;
        response["request_id"] = request_id;
        return deps_.build_json_response(
            200, response,
            request_contract_support.BuildInteractionResponseHeaders(request_id));
      }
      if (request.method == "DELETE") {
        if (!conversation_service.DeleteSession(
                db_path_, plane_name, *principal, session_id)) {
          return build_standalone_error(404, "session_not_found",
                                        "conversation session was not found",
                                        false);
        }
        return deps_.build_json_response(
            200,
            json{
                {"request_id", request_id},
                {"plane_name", plane_name},
                {"session_id", session_id},
                {"status", "deleted"},
                {"naim",
                 request_contract_support.BuildInteractionContractMetadata(
                     resolution, request_id)},
            },
            request_contract_support.BuildInteractionResponseHeaders(
                request_id));
      }
      const auto payload = conversation_service.BuildSessionDetailPayload(
          db_path_, plane_name, *principal, session_id);
      if (!payload.has_value()) {
        return build_standalone_error(404, "session_not_found",
                                      "conversation session was not found",
                                      false);
      }
      json response = *payload;
      response["request_id"] = request_id;
      response["naim"] =
          request_contract_support.BuildInteractionContractMetadata(
              resolution, request_id, session_id);
      return deps_.build_json_response(
          200, response,
          request_contract_support.BuildInteractionResponseHeaders(request_id));
    } catch (const ControllerTransportError &error) {
      return build_standalone_error(503, "plane_transport_unavailable",
                                    error.what(), true);
    } catch (const std::exception &error) {
      return build_standalone_error(404, "plane_not_found", error.what(),
                                    false);
    }
  }

  if (interaction_chat_pos != std::string::npos &&
      (interaction_chat_pos +
               std::string("/interaction/chat/completions").size() ==
           remainder.size() ||
       remainder.substr(interaction_chat_pos) ==
           "/interaction/chat/completions/prepare")) {
    const bool prepare_only = remainder.ends_with("/prepare");
    const std::string request_id = request_identity_support.GenerateRequestId();
    const std::string plane_name = remainder.substr(0, interaction_chat_pos);
    const auto build_standalone_error =
        [&](int status_code, const std::string &code,
            const std::string &message, bool retryable,
            const std::optional<std::string> &reason = std::nullopt,
            const std::optional<std::string> &served_model_name = std::nullopt,
            const std::optional<std::string> &active_model_id = std::nullopt,
            const json &details = json::object()) {
          return deps_.build_json_response(
              status_code,
              interaction_responder.BuildStandaloneErrorPayload(
                  request_id, code, message, retryable, plane_name, reason,
                  served_model_name, active_model_id, details),
              request_contract_support.BuildInteractionResponseHeaders(
                  request_id));
        };
    if (request.method != "POST") {
      return build_standalone_error(
          405, "method_not_allowed",
          "interaction chat completions endpoint accepts POST only", false);
    }
    try {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto authenticated =
          auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), plane_name);
      if (!authenticated.has_value()) {
        return build_standalone_error(401, "unauthorized",
                                      kPlaneCredentialMessage, false);
      }
      PlaneInteractionResolution resolution =
          interaction_service_.ResolvePlane(db_path_, plane_name);
      // A multi-model plane serves the request with the model of the
      // requested profile, or with the model that the request names.
      const auto member_plane = naim::ResolveModelMemberPlane(
          resolution.desired_state, json::parse(request.body, nullptr, false));
      if (!member_plane.empty()) {
        resolution = interaction_service_.ResolvePlane(db_path_, member_plane);
      }
      const auto build_plane_error =
          [&](int status_code, const std::string &code,
              const std::string &message, bool retryable,
              const json &details = json::object()) {
            return deps_.build_json_response(
                status_code,
                interaction_responder.BuildPlaneErrorPayload(
                    resolution, request_id, code, message, retryable, details),
                request_contract_support.BuildInteractionResponseHeaders(
                    request_id));
          };
      if (!resolution.status_payload.value("interaction_enabled", false)) {
        return build_plane_error(
            409, "interaction_disabled",
            "interaction is available only for plane_mode=llm", false);
      }
      if (!resolution.status_payload.value("ready", false) ||
          !resolution.target.has_value()) {
        return build_plane_error(409, "plane_not_ready",
                                 "plane interaction target is not ready", true);
      }
      const InteractionRequestValidator validator;
      InteractionRequestContext request_context;
      request_context.request_id = request_id;
      if (const auto validation_error = validator.ValidateAndNormalizeRequest(
              resolution, validator.ParsePayload(request.body),
              &request_context)) {
        return build_plane_error(
            validation_error->code == "model_mismatch" ? 409 : 400,
            validation_error->code, validation_error->message,
            validation_error->retryable, validation_error->details);
      }
      if (const auto error = naim::controller::SelectInteractionProfile(
              resolution, request_context.payload))
        return build_plane_error(400, error->code, error->message, false);
      const auto managed_inference = request.headers.find("x-naim-managed-inference");
      if (managed_inference != request.headers.end()) {
        if (managed_inference->second != "required" ||
            !ManagedInferencePolicy{}.IsRuntimeReady(resolution) ||
            !ProvidedContextPolicy{}.IsProvidedOnly(request_context.payload))
          return build_plane_error(409, "managed_inference_configuration_required",
              "Managed inference requires a direct cancellable runtime, protected provided context, one vLLM or llama.cpp replica and sequence, and explicitly disabled prefix caching", false);
        request_context.managed_inference = true;
      }
      // Only managed operations allows the plane skills: it checked the
      // binding and the policy of the caller before the request.
      if (request_context.payload.contains("plane_skills")) {
        if (!request_context.managed_inference)
          return build_plane_error(400, "plane_skills_require_managed_inference",
                                   "plane_skills is accepted only in managed inference", false);
        try {
          ProvidedContextPolicy{}.Validate(request_context.payload);
        } catch (const std::invalid_argument &error) {
          return build_plane_error(400, "invalid_context_mode", error.what(), false);
        }
        request_context.managed_plane_skills =
            request_context.payload.at("plane_skills").get<bool>();
        request_context.payload.erase("plane_skills");
      }
      const auto principal = ResolveInteractionRequestPrincipal(
          store, authenticated, plane_name, InteractionSubjectId(request));
      if (!principal.has_value()) {
        return build_plane_error(403, "subject_scope_forbidden",
                                 "external subject requires a scoped service account", false);
      }
      if (prepare_only) {
        if (!ProvidedContextPolicy{}.IsProvidedOnly(request_context.payload) ||
            request_context.payload.value("stream", false) ||
            request_context.payload.contains("stream_options"))
          return build_plane_error(
              400, "provided_preparation_required",
              "Preparation requires nonstreaming provided context", false);
        auto prepared = interaction_service_.ProxyJson(
            resolution, request_id, "POST", "/v1/chat/completions/prepare",
            request_context.payload.dump());
        if (prepared.status_code >= 200 && prepared.status_code < 300) {
          std::size_t acknowledgements = 0;
          for (const auto &[name, value] : prepared.headers)
            if (LowercaseCopy(name) == "x-naim-context-mode") {
              if (value != "provided_only")
                return build_plane_error(
                    502, "provided_context_not_confirmed",
                    "Preparation did not confirm provided context", false);
              ++acknowledgements;
            }
          if (acknowledgements != 1)
            return build_plane_error(
                502, "provided_context_not_confirmed",
                "Preparation did not confirm provided context", false);
        }
        return prepared;
      }
      if (const auto validation_error =
              InteractionConversationService().PrepareRequest(
                  db_path_, resolution, *principal, &request_context)) {
        return build_plane_error(
            InteractionErrorStatusCode(*validation_error),
            validation_error->code, validation_error->message,
            validation_error->retryable, validation_error->details);
      }
      if (const auto error =
              ConfigureInteractionDispatch(request.headers, request_context))
        return build_plane_error(400, error->code, error->message, false);
      if (const auto validation_error =
              interaction_service_.ResolveRequestContext(resolution,
                                                         &request_context)) {
        return build_plane_error(
            InteractionErrorStatusCode(*validation_error),
            validation_error->code, validation_error->message,
            validation_error->retryable, validation_error->details);
      }
      // A call of a plane-scoped service, managed or not, takes a turn of its
      // role in the office of the plane: the roles get the model in the order
      // of their priority. A plane without an office has no turn.
      std::unique_ptr<PlaneOfficeCallTurn> office_turn;
      try {
        office_turn = PlaneOfficeCallTurn::Take(
            request.headers, request_context.owner_kind, request_id,
            request_context.managed_inference ? "managed" : "interaction",
            std::chrono::milliseconds(request_context.dispatch_timeout_ms),
            [&] { return std::make_unique<PlaneOfficeTransport>(db_path_, plane_name); });
      } catch (const OfficeTurnError &error) {
        return build_plane_error(error.status(), error.code(), error.what(),
                                 error.retryable());
      }
      try {
        naim::controller::InteractionSessionResult result;
        try {
          result =
              interaction_service_.ExecuteSession(resolution, request_context);
          if (office_turn)
            office_turn->Finish(true, "model call done");
        } catch (const InteractionUpstreamHttpError &error) {
          if (office_turn)
            office_turn->Finish(false, error.code());
          throw;
        } catch (const std::exception &error) {
          if (office_turn)
            office_turn->Finish(false, "model call failed");
          throw std::runtime_error(std::string("execute_session: ") +
                                   error.what());
        }
        if (const auto persist_error = [&]() {
              try {
                return InteractionConversationService().PersistResponse(
                    db_path_, resolution, &request_context, result);
              } catch (const std::exception &error) {
                throw std::runtime_error(std::string("persist_response: ") +
                                         error.what());
              }
            }()) {
          return build_plane_error(InteractionErrorStatusCode(*persist_error),
                                   persist_error->code, persist_error->message,
                                   persist_error->retryable,
                                   persist_error->details);
        }
        try {
          return interaction_service_.BuildSessionResponse(
              resolution, request_context, result);
        } catch (const std::exception &error) {
          throw std::runtime_error(std::string("build_session_response: ") +
                                   error.what());
        }
      } catch (const InteractionUpstreamHttpError &error) {
        return build_plane_error(error.status_code(), error.code(),
                                 error.user_message(), error.retryable(),
                                 error.details());
      } catch (const std::exception &error) {
        const std::string lowered = LowercaseCopy(error.what());
        const bool timeout_like =
            lowered.find("timed out") != std::string::npos ||
            lowered.find("timeout") != std::string::npos;
        return build_plane_error(timeout_like ? 504 : 502,
                                 timeout_like ? "upstream_timeout"
                                              : "upstream_invalid_response",
                                 error.what(), true);
      }
    } catch (const ControllerTransportError &error) {
      return build_standalone_error(503, "plane_transport_unavailable",
                                    error.what(), true);
    } catch (const std::exception &error) {
      return build_standalone_error(404, "plane_not_found", error.what(),
                                    false);
    }
  }

  const auto interaction_stream_pos =
      remainder.find("/interaction/chat/completions/stream");
  if (interaction_stream_pos != std::string::npos &&
      interaction_stream_pos +
              std::string("/interaction/chat/completions/stream").size() ==
          remainder.size()) {
    return deps_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  return deps_.build_json_response(404, json{{"status", "not_found"}}, {});
}

HttpResponse ControllerHttpRouter::MissingCredentialResponse(
    naim::ControllerStore &store, const HttpRequest &request) const {
  if (!IsSessionOnlyPath(request.path) &&
      auth_support_.HasActiveAccessKey(store, naim::controller::AuthRequestCredentials::From(request))) {
    return deps_.build_json_response(
        403,
        json{{"status", "forbidden"},
             {"message", "the access key does not have the required scope"}},
        {});
  }
  return deps_.build_json_response(
      401,
      json{{"status", "unauthorized"}, {"message", "authentication required"}},
      {{"Set-Cookie", naim::controller::HttpRequestReader::ClearSessionCookieHeader(request, auth_support_.ResolvePublicBasePath())}});
}

std::optional<HttpResponse>
ControllerHttpRouter::AuthorizeOperatorStream(const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    if (auth_support_.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request))
            .has_value()) {
      return std::nullopt;
    }
  } catch (const std::exception &) {
    return deps_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", "stream authentication failed"}},
        {});
  }
  return deps_.build_json_response(
      401,
      json{{"status", "unauthorized"}, {"message", "authentication required"}},
      {{"Set-Cookie", naim::controller::HttpRequestReader::ClearSessionCookieHeader(request, auth_support_.ResolvePublicBasePath())}});
}

bool ControllerHttpRouter::AuthenticateOfficeReader(
    naim::ControllerStore &store, const HttpRequest &request,
    const std::string &plane_name, const std::string &office_suffix) const {
  if (request.method != "GET" ||
      (office_suffix != "" && office_suffix != "/" &&
       office_suffix != "/events" && office_suffix != "/stream")) {
    return false;
  }
  return auth_support_
      .AuthenticatePlaneServiceAccount(store, naim::controller::AuthRequestCredentials::From(request), plane_name,
                                       "agents:invoke")
      .has_value();
}

void ControllerHttpRouter::StreamPlaneOffice(
    const naim::platform::SocketHandle client_fd,
    const HttpRequest &request) const {
  const auto refuse = [&](int status, const std::string &code,
                          const std::string &message) {
    ControllerNetworkManager::SendHttpResponse(
        client_fd,
        deps_.build_json_response(
            status,
            json{{"status", "error"},
                 {"error", {{"code", code}, {"message", message}}},
                 {"message", message}},
            {}));
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
  };
  const auto plane_name = PlaneOfficeStreamRequest::PlaneName(request);
  const auto after = PlaneOfficeStreamRequest::StartAfter(request);
  if (!plane_name.has_value()) {
    refuse(404, "not_found", "unknown office stream");
    return;
  }
  if (!after.has_value()) {
    refuse(400, "invalid_request", "after must be a whole number");
    return;
  }
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    if (!auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), *plane_name)
             .has_value() &&
        !AuthenticateOfficeReader(store, request, *plane_name, "/stream")) {
      refuse(401, "unauthorized", kPlaneCredentialMessage);
      return;
    }
  } catch (const std::exception &) {
    refuse(500, "internal_error", "stream authentication failed");
    return;
  }
  PlaneOfficeStreamServer::Serve(client_fd, db_path_, *plane_name, *after);
}

HttpResponse
ControllerHttpRouter::HandleRequest(const HttpRequest &request) const {
  auth_support_.CleanupExpiredPendingAuthFlows();
  if (const auto response = ManagedOperationsHttpService{}.TryHandle(
          db_path_, auth_support_, request))
    return *response;
  if (const auto response = PlaneSkillEgressGrantHttpService{}.TryHandle(
          db_path_, auth_support_, request))
    return *response;
  if (const auto mcp = HandleMcpRequest(db_path_, auth_support_, request,
          [this](const HttpRequest &operation) { return HandleRequest(operation); }))
    return *mcp;
  if (request.path == "/health" || request.path == "/api/v1/health") {
    if (request.method != "GET") {
      return deps_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return deps_.build_json_response(
        200, health_service_.BuildPayload(db_path_), {});
  }
  if (IsHostdOperatorRequest(request.path)) {
    try {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto user =
          auth_support_.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
      const auto service =
          user.has_value() ? std::nullopt
                           : auth_support_.AuthenticateControllerServiceAccount(
                                 store, naim::controller::AuthRequestCredentials::From(request),
                                 RequiredControllerServiceScope(request.method,
                                                                request.path)
                                     .value_or(std::string{}));
      if (!user.has_value() && !service.has_value()) {
        return MissingCredentialResponse(store, request);
      }
      if (!IsReadMethod(request) && user.has_value() &&
          user->first.role != "admin") {
        return deps_.build_json_response(
            403,
            json{{"status", "forbidden"},
                 {"message", "administrator role required for node changes"}},
            {});
      }
    } catch (const std::exception &error) {
      return deps_.build_json_response(500,
                                       json{{"status", "internal_error"},
                                            {"message", error.what()},
                                            {"path", request.path}},
                                       {});
    }
  }
  const RoutedRequest routed(request);
  for (const auto &handler : pre_auth_handlers_) {
    if (const auto response =
            handler->TryHandle(db_path_, default_artifacts_root_, routed);
        response.has_value()) {
      return *response;
    }
  }
  if (auto response = HandleEmailRequest(db_path_, auth_support_, routed)) return *response;
  if (request.method == "GET" && ui_root_.has_value()) {
    if (const auto static_path =
            deps_.resolve_ui_request_path(*ui_root_, request.path);
        static_path.has_value()) {
      try {
        return deps_.build_static_file_response(*static_path);
      } catch (const std::exception &error) {
        return deps_.build_json_response(500,
                                         json{{"status", "internal_error"},
                                              {"message", error.what()},
                                              {"path", request.path}},
                                         {});
      }
    }
  }
  if (ControllerHttpServerSupport::StartsWithPath(request.path, "/api/v1/") &&
      request.path != "/api/v1/health" &&
      !ControllerHttpServerSupport::StartsWithPath(request.path,
                                                   "/api/v1/hostd/")) {
    if (IsKnowledgeVaultRequest(request.path)) {
      bool operator_caller = false;
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        const auto plane_name =
            ExtractPlaneFeatureRequestName(request.path, "/knowledge-vault");
        const bool content_request = !IsKnowledgeVaultControlRequest(request.path);
        std::string selected_service_id = "kv_default";
        if (content_request) {
          if (plane_name.has_value()) {
            if (const auto desired = store.LoadDesiredState(*plane_name); desired.has_value()) {
              selected_service_id = KnowledgeVaultHttpService::PlaneServiceId(*desired);
            }
          } else if (const auto selected = request.query_params.find("service_id");
                     selected != request.query_params.end() && !selected->second.empty()) {
            selected_service_id = selected->second;
          }
        }
        const auto selected_record = content_request
            ? KnowledgeVaultServiceRepository{}.LoadService(db_path_, selected_service_id)
            : std::nullopt;
        const auto selected_state = selected_record.has_value()
            ? json::parse(selected_record->desired_state_json, nullptr, false)
            : json::object();
        const bool archive_request = selected_state.is_object() &&
            selected_state.value("read_only", false);
        auto authenticated =
            plane_name.has_value()
                ? auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), *plane_name)
                : auth_support_.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
        if (!authenticated.has_value() && !plane_name.has_value() &&
            (request.path == "/api/v1/knowledge-vault/candidates" ||
             request.path == "/api/v1/knowledge-vault/status" ||
             request.path == "/api/v1/knowledge-vault/elect" ||
             request.path == "/api/v1/knowledge-vault/apply" ||
             request.path == "/api/v1/knowledge-vault/attach")) {
          authenticated = auth_support_.AuthenticateControllerServiceAccount(
              store, naim::controller::AuthRequestCredentials::From(request), "knowledge:reconcile");
        }
        if (!authenticated.has_value() && !plane_name.has_value() &&
            archive_request && content_request) {
          authenticated = auth_support_.AuthenticateControllerServiceAccount(
              store, naim::controller::AuthRequestCredentials::From(request), "knowledge:archive:read");
        }
        if (!authenticated.has_value() && !plane_name.has_value() && request.method == "POST" &&
            (request.path == "/api/v1/knowledge-vault/graph-activity" ||
             request.path == "/api/v1/knowledge-vault/graph-overview" ||
             request.path == "/api/v1/knowledge-vault/graph-neighborhood")) {
          authenticated = auth_support_.AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(request), "knowledge:read");
        }
        if (!authenticated.has_value()) {
          return deps_.build_json_response(
              401,
              json{{"status", "unauthorized"},
                   {"message", "knowledge vault authentication required"}},
              {});
        }
        // An administrator (not a service account of one).
        operator_caller = authenticated->second.session_kind != "service" &&
                          authenticated->first.role == "admin";
        if (archive_request) {
          if (!KnowledgeVaultHttpService::IsReadOnlyRequest(request)) {
            return deps_.build_json_response(
                405,
                json{{"status", "method_not_allowed"},
                     {"message", "archive is read-only"}},
                {});
          }
          if (!(authenticated->second.session_kind == "web" &&
                authenticated->first.role == "admin") &&
              !HasServiceScope(store, authenticated->second, "knowledge:archive:read")) {
            return deps_.build_json_response(
                403,
                json{{"status", "forbidden"},
                     {"message", "knowledge:archive:read scope is required"}},
                {});
          }
        }
        if (authenticated->second.session_kind == "service") {
          const auto account =
              store.LoadServiceAccountById(authenticated->second.principal_id);
          const auto scopes = account.has_value()
                                  ? json::parse(account->scopes_json, nullptr, false)
                                  : json::array();
          const auto has_scope = [&](std::string_view scope) {
            return scopes.is_array() &&
                   std::find(scopes.begin(), scopes.end(), scope) != scopes.end();
          };
          if (has_scope("subject:access")) {
            const std::string sync_root = plane_name.has_value()
                ? "/api/v1/planes/" + *plane_name + "/knowledge-vault/client-sync/" : "";
            const bool exporting = !sync_root.empty() && request.path == sync_root + "export";
            const bool pushing = !sync_root.empty() && request.path == sync_root + "push";
            if (request.method == "POST" && (exporting || pushing)) {
              const auto subject = ResolveInteractionSubjectPrincipal(
                  store, authenticated, *plane_name, InteractionSubjectId(request));
              const auto desired = store.LoadDesiredState(*plane_name);
              if (!subject.has_value() || !desired.has_value() || !request.query_params.empty() ||
                  (exporting && !has_scope("knowledge:read")) ||
                  (pushing && !has_scope("knowledge:write") && !has_scope("knowledge:delete"))) {
                return deps_.build_json_response(403, json{{"status", "subject_sync_forbidden"}}, {});
              }
              naim::knowledge::ClientSyncAccessContext access{
                  *plane_name, subject->owner_kind,
                  desired->knowledge.has_value() ? desired->knowledge->selected_knowledge_ids
                                                 : std::vector<std::string>{},
                  has_scope("knowledge:read"), has_scope("knowledge:write"),
                  has_scope("knowledge:delete")};
              auto payload = json::parse(request.body, nullptr, false);
              try {
                naim::knowledge::ClientSyncAccessCodec{}.ValidateExpectedSyncIdentity(
                    payload, access);
              } catch (const naim::knowledge::ClientSyncAccessDenied&) {
                return deps_.build_json_response(
                    409, json{{"status", "sync_identity_changed"}}, {});
              } catch (const std::invalid_argument&) {
                return deps_.build_json_response(
                    400, json{{"status", "invalid_client_sync_request"}}, {});
              }
              // The service adds the runtime authority header only from `access`.
              // KnowledgeVaultRequest has no field for this header.
              payload.erase("expected_sync_identity");
              if (exporting) payload.erase("protocol_version");
              KnowledgeVaultRequest internal;
              internal.method = "POST";
              internal.body = payload.dump();
              internal.content_type = "application/json";
              internal.service_id = desired->knowledge.has_value()
                  ? desired->knowledge->service_id : std::string{};
              return KnowledgeVaultService{}.ProxyServiceRequest(
                  db_path_, internal, exporting ? "/v1/client-sync/export" : "/v1/client-sync/push",
                  10000, access);
            }
            return deps_.build_json_response(
                403,
                json{{"status", "forbidden"},
                     {"message", "subject-scoped accounts must use the subjects API"}},
                {});
          }
          const bool destructive_knowledge_request =
              request.method == "DELETE" ||
              request.path.ends_with("/knowledge-vault/blocks/purge-batch") ||
              request.path.ends_with("/knowledge-vault/blocks/purge-prefix");
          const bool mutating_knowledge_request =
              !KnowledgeVaultHttpService::IsReadOnlyRequest(request);
          if (destructive_knowledge_request && !has_scope("knowledge:delete")) {
            return deps_.build_json_response(
                403,
                json{{"status", "forbidden"},
                     {"message", "knowledge:delete scope is required"}},
                {});
          }
          const bool reconcile_request =
              request.path == "/api/v1/knowledge-vault/elect" ||
              request.path == "/api/v1/knowledge-vault/apply" ||
              request.path == "/api/v1/knowledge-vault/attach";
          if (mutating_knowledge_request && !destructive_knowledge_request &&
              !has_scope(reconcile_request ? "knowledge:reconcile" : "knowledge:write")) {
            const std::string required_scope =
                reconcile_request ? "knowledge:reconcile" : "knowledge:write";
            return deps_.build_json_response(
                403,
                json{{"status", "forbidden"},
                     {"message", required_scope + " scope is required"}},
                {});
          }
        } else if (authenticated->first.role != "admin" &&
                   // A name with more than one segment is a route of another
                   // handler, for example a skill with the id knowledge-vault.
                   !(plane_name.has_value() && plane_name->contains('/')) &&
                   !KnowledgeVaultHttpService::IsOpenForUser(request)) {
          return deps_.build_json_response(
              403,
              json{{"status", "forbidden"},
                   {"message",
                    "administrator role required for knowledge vault changes"}},
              {});
        }
      } catch (const std::exception &) {
        return deps_.build_json_response(
            500,
            json{{"status", "internal_error"},
                 {"message", "knowledge vault authentication failed"}},
            {});
      }
      // Private owner data is open only through the owner routes; an
      // administrator keeps the raw routes.
      HttpRequest guarded = request;
      if (!operator_caller) {
        if (auto refused = KnowledgeVaultHttpService::GuardProtectedKnowledge(&guarded)) {
          return *refused;
        }
        KnowledgeVaultHttpService::LimitToPlane(&guarded);
        KnowledgeVaultHttpService::ClosePrivateRecords(&guarded);
      }
      const RoutedRequest guarded_routed(guarded);
      for (const auto &handler : post_auth_handlers_) {
        if (const auto response =
                handler->TryHandle(db_path_, default_artifacts_root_, guarded_routed);
            response.has_value()) {
          return *response;
        }
      }
    }
    if (IsMaglevMeshRequest(request.path)) {
      for (const auto &handler : post_auth_handlers_) {
        if (const auto response =
                handler->TryHandle(db_path_, default_artifacts_root_, routed);
            response.has_value()) {
          return *response;
        }
      }
    }
    const bool interaction_request = IsPlaneInteractionRequest(request.path);
    const bool skills_request = IsPlaneSkillsRequest(request.path);
    const bool browsing_request = IsPlaneBrowsingRequest(request.path);
    const bool voice_request = IsPlaneVoiceRequest(request.path);
    const bool voice_maker_request = IsPlaneVoiceMakerRequest(request.path);
    const bool app_request = IsPlaneAppRequest(request.path);
    const bool office_request = IsPlaneOfficeRequest(request.path);
    const bool reflection_request = IsPlaneReflectionRequest(request.path);
    const bool webgateway_routes_enabled =
        request.listener_host.empty()
            ? webgateway_routes_enabled_
            : serve_support::ControllerListenerPolicy{}
                  .WebGatewayRoutesEnabledForListener(request.listener_host);
    if (browsing_request && !webgateway_routes_enabled) {
      return deps_.build_json_response(404,
                                       json{{"status", "not_found"},
                                            {"path", request.path},
                                            {"method", request.method}},
                                       {});
    }
    if (reflection_request) {
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        const auto plane_name =
            ExtractPlaneFeatureRequestName(request.path, "/reflection");
        if (!plane_name.has_value() ||
            !auth_support_.AuthenticatePlaneOffice(store, naim::controller::AuthRequestCredentials::From(request),
                                                   *plane_name)) {
          return deps_.build_json_response(
              401,
              json{{"status", "unauthorized"},
                   {"message",
                    "only the office of the plane runs reflection tools"}},
              {});
        }
      } catch (const std::exception &error) {
        return deps_.build_json_response(500,
                                         json{{"status", "internal_error"},
                                              {"message", error.what()},
                                              {"path", request.path}},
                                         {});
      }
    } else if (!interaction_request && !skills_request && !browsing_request &&
        !voice_request && !voice_maker_request && !app_request &&
        !office_request) {
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        const auto authenticated_user =
            auth_support_.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
        const auto required_service_scope =
            RequiredControllerServiceScope(request.method, request.path);
        const auto authenticated_service =
            !authenticated_user.has_value() &&
                    required_service_scope.has_value()
                ? auth_support_.AuthenticateControllerServiceAccount(
                      store, naim::controller::AuthRequestCredentials::From(request), *required_service_scope)
                : std::nullopt;
        if (!authenticated_user.has_value() &&
            !authenticated_service.has_value()) {
          return MissingCredentialResponse(store, request);
        }
        if (!IsReadMethod(request) && authenticated_user.has_value() &&
            authenticated_user->first.role != "admin" &&
            !(authenticated_user->first.role == "training_operator" &&
              request.path.starts_with("/api/v1/training/") &&
              !request.path.starts_with("/api/v1/training/executors") &&
              !request.path.starts_with("/api/v1/training/peers") &&
              !request.path.starts_with("/api/v1/training/controller-links") &&
              !request.path.starts_with("/api/v1/training/runtime") &&
              !request.path.starts_with("/api/v1/training/credentials"))) {
          return deps_.build_json_response(
              403,
              json{{"status", "forbidden"},
                   {"message",
                    "administrator role required for control-plane changes"}},
              {});
        }
      } catch (const std::exception &error) {
        return deps_.build_json_response(500,
                                         json{{"status", "internal_error"},
                                              {"message", error.what()},
                                              {"path", request.path}},
                                         {});
      }
    } else if (skills_request || browsing_request || voice_request ||
               voice_maker_request || app_request || office_request) {
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        std::optional<std::string> plane_name;
        if (skills_request) {
          plane_name = ExtractPlaneFeatureRequestName(request.path, "/skills");
        } else if (browsing_request) {
          plane_name =
              ExtractPlaneFeatureRequestName(request.path, "/webgateway");
        } else if (voice_request) {
          plane_name =
              ExtractPlaneFeatureRequestName(request.path, "/voice-listener");
        } else if (voice_maker_request) {
          plane_name =
              ExtractPlaneFeatureRequestName(request.path, "/voice-maker");
        } else if (office_request) {
          plane_name = ExtractPlaneFeatureRequestName(request.path, "/office");
        } else {
          plane_name = ExtractPlaneFeatureRequestName(request.path, "/apps");
        }
        if (plane_name.has_value()) {
          const auto desired_state = store.LoadDesiredState(*plane_name);
          const bool trusted_runtime_sync =
              desired_state.has_value() &&
              IsTrustedPlaneRuntimeSkillsSyncRequest(
                  request, *plane_name, *desired_state,
                  store.LoadPlaneRuntimeToken(*plane_name));
          const auto office_suffix = [&] {
            const std::string prefix =
                "/api/v1/planes/" + *plane_name + "/office";
            return request.path.size() >= prefix.size()
                       ? request.path.substr(prefix.size())
                       : std::string();
          };
          const auto authenticated =
              trusted_runtime_sync
                  ? std::nullopt
                  : auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request),
                                                           *plane_name);
          if (!trusted_runtime_sync && !authenticated.has_value() &&
              !(office_request &&
                AuthenticateOfficeReader(store, request, *plane_name,
                                         office_suffix()))) {
            return deps_.build_json_response(
                401,
                json{{"status", "unauthorized"},
                     {"message", kPlaneCredentialMessage}},
                {});
          }
          // An office approval decision: the office records the principal
          // of the checked credential.
          if (office_request && authenticated.has_value() &&
              PlaneOfficeService::IsApprovalDecision(request.method,
                                                     office_suffix())) {
            return PlaneOfficeHttpService::Handle(
                db_path_, *plane_name, request, office_suffix(),
                PlaneOfficeService::DeciderOf(authenticated->first,
                                              authenticated->second));
          }
        }
      } catch (const std::exception &error) {
        return deps_.build_json_response(500,
                                         json{{"status", "internal_error"},
                                              {"message", error.what()},
                                              {"path", request.path}},
                                         {});
      }
    }
  }
  for (const auto &handler : post_auth_handlers_) {
    if (const auto response =
            handler->TryHandle(db_path_, default_artifacts_root_, routed);
        response.has_value()) {
      return *response;
    }
  }
  if (ControllerHttpServerSupport::StartsWithPath(request.path,
                                                  "/api/v1/planes/")) {
    return HandlePlaneInteractionRequest(request);
  }
  if (request.path == "/api/v1/events/stream") {
    return deps_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  if (request.path == "/api/v1/live/stream") {
    return deps_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  if (request.path == "/api/v1/telemetry/stream") {
    return deps_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  if (request.path == "/api/v1/retry-host-assignment") {
    if (request.method != "POST") {
      return deps_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const auto assignment_id = FindQueryInt(request, "id");
    if (!assignment_id.has_value()) {
      return deps_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required query parameter 'id'"}},
          {});
    }
    try {
      return deps_.build_json_response(
          200,
          BuildControllerActionPayload(
              deps_.execute_retry_host_assignment_action(db_path_,
                                                         *assignment_id)),
          {});
    } catch (const std::exception &error) {
      return deps_.build_json_response(500,
                                       json{{"status", "internal_error"},
                                            {"message", error.what()},
                                            {"path", request.path}},
                                       {});
    }
  }
  return deps_.build_json_response(404,
                                   json{{"status", "not_found"},
                                        {"path", request.path},
                                        {"method", request.method}},
                                   {});
}

} // namespace naim::controller
