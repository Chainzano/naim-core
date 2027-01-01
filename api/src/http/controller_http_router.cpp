#include "naim/api/http/controller_http_router.h"
#include "naim/api/http/route_access.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/mcp/mcp_http.h"
#include "naim/api/notifications/email_http.h"
#include "naim/http/controller_http_transport.h"

#include "naim/api/http/controller_listener_policy.h"
#include "naim/control/auth/controller_route_scopes.h"

#include <algorithm>
#include <memory>
#include <string_view>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/interaction/managed_operations_http_service.h"
#include "naim/api/interaction/plane_interaction_http_service.h"
#include "naim/api/knowledge/knowledge_vault_http_reply.h"
#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/api/office/plane_office_http_service.h"
#include "naim/api/office/plane_office_stream_request.h"
#include "naim/api/office/plane_office_stream_server.h"
#include "naim/api/skills/plane_skill_egress_grant_http_service.h"
#include "naim/control/infra/controller_action.h"
#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/control/interaction/interaction_dispatch_registry.h"
#include "naim/control/interaction/active_device_dispatch.h"
#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/control/office/plane_office_service.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_network_manager.h"
#include "naim/http/http_request_reader.h"
#include "naim/knowledge/client_sync_access_codec.h"
#include "naim/state/plane_runtime_token.h"
#include "naim/state/sqlite_store.h"

using nlohmann::json;

namespace naim::controller {
namespace {

std::optional<int> FindQueryInt(const HttpRequest &request,
                                const std::string &key) {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return std::stoi(it->second);
}

// The plane skill catalog and the package blobs of its skills: the reads of
// the skills runtime replica.
bool IsPlaneSkillsSyncRequest(const RoutedRequest &request) {
  static const RouteList<bool> catalog{{"planes.skills.list", true}};
  static const RouteList<bool> package{{"planes.skills.package", true}};
  if (catalog.Find(request) != nullptr) {
    return true;
  }
  if (package.Find(request) == nullptr) {
    return false;
  }
  const std::string &sha256 = request.Argument("sha256");
  return sha256.size() == 64 &&
         std::all_of(sha256.begin(), sha256.end(), [](char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

// The skills replica of the plane proves itself with the plane runtime token.
// The X-Naim-Plane-Runtime-* headers only name the replica.
bool IsTrustedPlaneRuntimeSkillsSyncRequest(
    const RoutedRequest &routed, const std::string &plane_name,
    const naim::DesiredState &desired_state,
    const std::optional<std::string> &plane_runtime_token) {
  const auto &request = routed.http();
  if (!IsPlaneSkillsSyncRequest(routed) ||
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

bool IsReadMethod(const HttpRequest &request) {
  return request.method == "GET" || request.method == "HEAD";
}

} // namespace

ControllerHttpRouter::ControllerHttpRouter(
    std::string db_path, std::string default_artifacts_root,
    bool webgateway_routes_enabled, AuthSupportService &auth_support,
    InteractionHttpService &interaction_service,
    ControllerHealthService &health_service,
    std::vector<std::unique_ptr<IControllerHttpRouteHandler>> pre_auth_handlers,
    std::vector<std::unique_ptr<IControllerHttpRouteHandler>>
        post_auth_handlers,
    const ControlNodeSettings &settings, Deps deps)
    : db_path_(std::move(db_path)),
      default_artifacts_root_(std::move(default_artifacts_root)),
      webgateway_routes_enabled_(webgateway_routes_enabled),
      auth_support_(auth_support),
      settings_(settings),
      address_(settings.sign_in),
      plane_interaction_service_(db_path_, auth_support_, interaction_service,
                                 settings.control, deps.build_json_response),
      health_service_(health_service),
      mcp_endpoint_(db_path_, settings),
      pre_auth_handlers_(std::move(pre_auth_handlers)),
      post_auth_handlers_(std::move(post_auth_handlers)),
      deps_(std::move(deps)) {}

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
      {{"Set-Cookie", address_.ClearSessionCookieHeader(request)}});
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
      {{"Set-Cookie", address_.ClearSessionCookieHeader(request)}});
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
  const auto plane_name = PlaneOfficeStreamRequest::PlaneName(RoutedRequest(request));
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
      refuse(401, "unauthorized", RouteAccess::kPlaneCredentialMessage);
      return;
    }
  } catch (const std::exception &) {
    refuse(500, "internal_error", "stream authentication failed");
    return;
  }
  PlaneOfficeStreamServer::Serve(client_fd, db_path_, settings_.control.node_names,
                                 *plane_name, *after);
}

HttpResponse
ControllerHttpRouter::HandleRequest(const HttpRequest &request) const {
  auth_support_.CleanupExpiredPendingAuthFlows();
  RoutedRequest routed(request);
  enum class DispatchCallback { Bind, Claim, Finish };
  static const RouteActions<DispatchCallback> dispatch_callbacks{
      {"runtime-callback.dispatch-bind", DispatchCallback::Bind},
      {"runtime-callback.dispatch-claim", DispatchCallback::Claim},
      {"runtime-callback.dispatch-finish", DispatchCallback::Finish}};
  if (dispatch_callbacks.HasPath(routed)) {
    const auto* callback = dispatch_callbacks.Find(routed);
    if (callback == nullptr)
      return deps_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
    const auto auth = request.headers.find("authorization");
    if (auth == request.headers.end() || auth->second.size() != 71 ||
        !auth->second.starts_with("Bearer "))
      return deps_.build_json_response(401, json{{"status", "unauthorized"}}, {});
    if (request.body.size() > 1024)
      return deps_.build_json_response(400, json{{"status", "invalid_dispatch_callback"}}, {});
    const auto payload = json::parse(request.body, nullptr, false);
    // The single-field form allows an older Interaction to report shadow binds.
    const bool legacy = *callback == DispatchCallback::Bind && payload.is_object() && payload.size() == 1;
    if (!payload.is_object() || !payload.value("replica", json{}).is_string() ||
        (!legacy && (payload.size() != 3 || !payload.value("nonce", json{}).is_string() ||
                     !payload.value("digest", json{}).is_string())))
      return deps_.build_json_response(400, json{{"status", "invalid_dispatch_callback"}}, {});
    try {
      auto& registry = InteractionDispatchRegistry::Instance();
      const auto capability = auth->second.substr(7);
      const auto plane = routed.Argument("id");
      const auto& replica = payload.at("replica").get_ref<const std::string&>();
      const auto nonce = payload.value("nonce", std::string{});
      const auto digest = payload.value("digest", std::string{});
      if (*callback == DispatchCallback::Finish) {
        if (!IsDispatchReservation(capability) || replica.empty() || nonce.empty() ||
            !IsDispatchReservation(digest))
          return deps_.build_json_response(400, json{{"status", "invalid_dispatch_callback"}}, {});
        ActiveDeviceDispatch::Finish(db_path_, plane, replica, capability, nonce, digest);
        return HttpResponse{.status_code = 204};
      }
      const auto status = *callback == DispatchCallback::Claim
          ? registry.ClaimReplica(capability, plane, db_path_, replica, nonce, digest)
          : registry.BindReplica(capability, plane, db_path_, replica, nonce, digest);
      if (status == 204) return HttpResponse{.status_code = 204};
      return deps_.build_json_response(status, json{{"status", "dispatch_callback_refused"}}, {});
    } catch (const std::exception&) {
      return deps_.build_json_response(503, json{{"status", "dispatch_callback_unavailable"}}, {});
    }
  }
  if (const auto response = ManagedOperationsHttpService(settings_.managed_operations)
                                .TryHandle(db_path_, auth_support_, routed))
    return *response;
  if (const auto response = PlaneSkillEgressGrantHttpService(settings_.control.node_names)
                                .TryHandle(db_path_, auth_support_, routed))
    return *response;
  const McpDispatch dispatch = [this](const HttpRequest &operation) {
    return HandleRequest(operation);
  };
  if (const auto response = mcp_endpoint_.TryHandle(routed, dispatch))
    return *response;
  if (const auto response =
          HandleMcpRequest(db_path_, auth_support_, settings_, routed, dispatch))
    return *response;
  static const RouteActions<bool> health_routes{{"health.check", true},
                                                {"system.status", true}};
  if (health_routes.HasPath(routed)) {
    if (health_routes.Find(routed) == nullptr) {
      return deps_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return deps_.build_json_response(
        200, health_service_.BuildPayload(db_path_), {});
  }
  const auto check = RouteAccess::Of(routed);
  if (check == RouteAccess::Check::kNodeOperator) {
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
  for (const auto &handler : pre_auth_handlers_) {
    if (const auto response =
            handler->TryHandle(db_path_, default_artifacts_root_, routed);
        response.has_value()) {
      return *response;
    }
  }
  if (auto response = HandleEmailRequest(db_path_, auth_support_, settings_, routed))
    return *response;
  if (check != RouteAccess::Check::kNone) {
    if (check == RouteAccess::Check::kKnowledgeVault) {
      // The routes that control the service. The others read or change its data.
      static const RouteList<bool> control_routes{
          {"knowledge.status", true}, {"knowledge.candidates", true},
          {"knowledge.elect", true},  {"knowledge.apply", true},
          {"knowledge.attach", true}, {"knowledge.stop", true},
          {"knowledge.unregister", true}};
      static const RouteList<bool> personal_admin_routes{
          {"knowledge.unregister", true}};
      static const RouteList<bool> reconcile_routes{
          {"knowledge.elect", true},
          {"knowledge.apply", true},
          {"knowledge.attach", true}};
      static const RouteList<bool> plane_routes{
          {"knowledge.plane.forward", true}};
      const std::string service_path =
          KnowledgeVaultHttpService::ServicePath(routed);
      bool operator_caller = false;
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        const auto plane_name =
            plane_routes.HasPath(routed)
                ? std::optional<std::string>(routed.Argument("id"))
                : std::nullopt;
        const bool content_request = !control_routes.HasPath(routed);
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
            (reconcile_routes.HasPath(routed) ||
             service_path == "/candidates" || service_path == "/status")) {
          authenticated = auth_support_.AuthenticateControllerServiceAccount(
              store, naim::controller::AuthRequestCredentials::From(request), "knowledge:reconcile");
        }
        if (!authenticated.has_value() && !plane_name.has_value() &&
            archive_request && content_request) {
          authenticated = auth_support_.AuthenticateControllerServiceAccount(
              store, naim::controller::AuthRequestCredentials::From(request), "knowledge:archive:read");
        }
        if (!authenticated.has_value() && !plane_name.has_value() && request.method == "POST" &&
            (service_path == "/graph-activity" ||
             service_path == "/graph-overview" ||
             service_path == "/graph-neighborhood")) {
          authenticated = auth_support_.AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(request), "knowledge:read");
        }
        if (!authenticated.has_value()) {
          return deps_.build_json_response(
              401,
              json{{"status", "unauthorized"},
                   {"message", "knowledge vault authentication required"}},
              {});
        }
        if (personal_admin_routes.Find(routed) &&
            (!authenticated->second.IsPersonal() || authenticated->first.role != "admin")) {
          return deps_.build_json_response(
              403,
              json{{"status", "forbidden"},
                   {"message", "administrator role required for knowledge vault changes"}},
              {});
        }
        // An administrator (not a service account of one).
        operator_caller = authenticated->second.session_kind != "service" &&
                          authenticated->first.role == "admin";
        if (archive_request) {
          if (!KnowledgeVaultHttpService::IsReadOnlyRequest(routed)) {
            return deps_.build_json_response(
                405,
                json{{"status", "method_not_allowed"},
                     {"message", "archive is read-only"}},
                {});
          }
          if (!(authenticated->second.IsPersonal() &&
                authenticated->first.role == "admin") &&
              !PlaneInteractionHttpService::HasServiceScope(
                  store, authenticated->second, "knowledge:archive:read")) {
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
                   std::find(scopes.begin(), scopes.end(), json(scope)) != scopes.end();
          };
          if (has_scope("subject:access")) {
            const bool exporting =
                plane_name.has_value() && service_path == "/client-sync/export";
            const bool pushing =
                plane_name.has_value() && service_path == "/client-sync/push";
            if (request.method == "POST" && (exporting || pushing)) {
              const auto subject = ResolveInteractionSubjectPrincipal(
                  store, authenticated, *plane_name,
                  PlaneInteractionHttpService::SubjectId(request));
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
              return KnowledgeVaultHttpReply::Of(
                  KnowledgeVaultService(settings_.control)
                      .ProxyServiceRequest(
                          db_path_, internal,
                          exporting ? "/v1/client-sync/export" : "/v1/client-sync/push", 10000,
                          access));
            }
            return deps_.build_json_response(
                403,
                json{{"status", "forbidden"},
                     {"message", "subject-scoped accounts must use the subjects API"}},
                {});
          }
          const bool destructive_knowledge_request =
              request.method == "DELETE" ||
              service_path == "/blocks/purge-batch" ||
              service_path == "/blocks/purge-prefix";
          const bool mutating_knowledge_request =
              !KnowledgeVaultHttpService::IsReadOnlyRequest(routed);
          if (destructive_knowledge_request && !has_scope("knowledge:delete")) {
            return deps_.build_json_response(
                403,
                json{{"status", "forbidden"},
                     {"message", "knowledge:delete scope is required"}},
                {});
          }
          const bool reconcile_request = reconcile_routes.HasPath(routed);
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
                   !KnowledgeVaultHttpService::IsOpenForUser(routed)) {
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
        if (auto refused = KnowledgeVaultHttpService::GuardProtectedKnowledge(
                service_path, &guarded)) {
          return *refused;
        }
        KnowledgeVaultHttpService::LimitToPlane(routed, &guarded);
        KnowledgeVaultHttpService::ClosePrivateRecords(service_path, &guarded);
      }
      const RoutedRequest guarded_routed(guarded);
      for (const auto &handler : post_auth_handlers_) {
        if (const auto response =
                handler->TryHandle(db_path_, default_artifacts_root_, guarded_routed);
            response.has_value()) {
          return *response;
        }
      }
      // The handlers below get the request without the limits from above.
      return deps_.build_json_response(
          404,
          json{{"status", "not_found"}, {"message", "knowledge vault route not found"}},
          {});
    }
    const bool office_request = check == RouteAccess::Check::kPlaneOffice;
    const bool webgateway_routes_enabled =
        request.listener_host.empty()
            ? webgateway_routes_enabled_
            : serve_support::ControllerListenerPolicy(
                  settings_.control.compose.controller_internal_host)
                  .WebGatewayRoutesEnabledForListener(request.listener_host);
    if (check == RouteAccess::Check::kPlaneBrowsing &&
        !webgateway_routes_enabled) {
      return deps_.build_json_response(404,
                                       json{{"status", "not_found"},
                                            {"path", request.path},
                                            {"method", request.method}},
                                       {});
    }
    if (check == RouteAccess::Check::kPlaneReflection) {
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        if (!auth_support_.AuthenticatePlaneOffice(
                store, naim::controller::AuthRequestCredentials::From(request),
                routed.Argument("id"))) {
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
    } else if (check == RouteAccess::Check::kController) {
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
        static const RouteList<bool> state_reads{{"planes.state", true}, {"planes.get", true}};
        if (!request.mcp_identity && state_reads.Find(routed)) {
          routed.can_edit_plane_state_ =
              (authenticated_user && authenticated_user->first.role == "admin") ||
              (authenticated_service && auth_support_.AuthenticateControllerServiceAccount(
                  store, naim::controller::AuthRequestCredentials::From(request), "planes:write"));
        }
        if (!IsReadMethod(request) && authenticated_user.has_value() &&
            authenticated_user->first.role != "admin" &&
            !(authenticated_user->first.role == "training_operator" &&
              IsTrainingOperatorPath(request.path))) {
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
    } else if (check == RouteAccess::Check::kPlane ||
               check == RouteAccess::Check::kPlaneBrowsing || office_request) {
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        const std::string &plane_name = routed.Argument("id");
        const auto desired_state = store.LoadDesiredState(plane_name);
        const bool trusted_runtime_sync =
            desired_state.has_value() &&
            IsTrustedPlaneRuntimeSkillsSyncRequest(
                routed, plane_name, *desired_state,
                store.LoadPlaneRuntimeToken(plane_name));
        const std::string office_suffix =
            office_request ? PlaneOfficeHttpService::PathSuffix(routed)
                           : std::string();
        const auto authenticated =
            trusted_runtime_sync
                ? std::nullopt
                : auth_support_.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request),
                                                         plane_name);
        if (!trusted_runtime_sync && !authenticated.has_value() &&
            !(office_request &&
              AuthenticateOfficeReader(store, request, plane_name,
                                       office_suffix))) {
          return deps_.build_json_response(
              401,
              json{{"status", "unauthorized"},
                   {"message", RouteAccess::kPlaneCredentialMessage}},
              {});
        }
        // An office approval decision: the office records the principal
        // of the checked credential.
        if (office_request && authenticated.has_value() &&
            PlaneOfficeService::IsApprovalDecision(request.method,
                                                   office_suffix)) {
          return PlaneOfficeHttpService::Handle(
              db_path_, settings_.control.node_names, plane_name, request, office_suffix,
              PlaneOfficeService::DeciderOf(authenticated->first,
                                            authenticated->second));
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
  if (auto response = plane_interaction_service_.TryHandle(routed)) return *response;
  // The HTTP server answers GET of a stream before the router.
  static const RouteList<bool> streams{{"events.stream", true},
                                       {"system.live.stream", true},
                                       {"system.telemetry.stream", true}};
  if (streams.HasPath(routed)) {
    return deps_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  static const RouteActions<bool> retry{{"nodes.assignments.retry", true}};
  if (retry.HasPath(routed)) {
    if (retry.Find(routed) == nullptr) {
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
