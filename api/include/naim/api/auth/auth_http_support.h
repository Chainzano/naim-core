#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/api/settings/control_node_settings.h"
#include "naim/control/auth/audit_actor.h"
#include "naim/control/auth/auth_payload_service.h"
#include "naim/control/auth/auth_pending_flows.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/http/public_address.h"

#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class AuthHttpSupport final {
 public:
  AuthHttpSupport(AuthSupportService& auth_support, const ControlNodeSettings& settings);

  AuthSupportService& auth_support() const { return auth_support_; }
  const PublicLinks& links() const { return links_; }
  const PublicAddress& address() const { return address_; }

  HttpResponse BuildJsonResponse(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  nlohmann::json BuildUserPayload(const naim::UserRecord& user) const;
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticateControllerUserSession(
      naim::ControllerStore& store,
      const HttpRequest& request) const;
  std::optional<naim::UserRecord> RequireControllerAdminUser(
      naim::ControllerStore& store,
      const HttpRequest& request) const;
  void RevokeControllerSession(
      naim::ControllerStore& store,
      const HttpRequest& request) const;
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticateControllerServiceAccount(
      naim::ControllerStore& store,
      const HttpRequest& request,
      const std::string& required_scope) const;
  std::string ResolveWebAuthnRpId(const HttpRequest& request) const;
  std::string ResolveWebAuthnOrigin(const HttpRequest& request) const;
  // false: a browser page of another origin sent the request, or a POST without
  // a JSON content type.
  bool IsSameOriginRequest(const HttpRequest& request) const;
  const std::string& ResolveWebAuthnRpName() const { return address_.WebAuthnRpName(); }
  nlohmann::json RunWebAuthnHelper(
      const std::string& action,
      const nlohmann::json& payload) const;
  std::string SessionCookieHeader(
      const std::string& token,
      const HttpRequest& request) const;
  std::string ClearSessionCookieHeader(const HttpRequest& request) const;
  bool IsSecureRequestTransport(const HttpRequest& request) const;
  std::string ResolveRequestRemoteAddress(const HttpRequest& request) const;
  // The actor of an audit event: the user, the address of the client and the
  // access key, if the request has one.
  AuditActor ActorOf(const std::pair<naim::UserRecord, naim::AuthSessionRecord>& caller,
                     const HttpRequest& request) const;
  // The actor of a request of an administrator, or nothing.
  std::optional<AuditActor> AuthenticateAdministrator(naim::ControllerStore& store,
                                                      const HttpRequest& request) const;
  std::string CreateControllerSession(
      naim::ControllerStore& store,
      int user_id,
      const std::string& session_kind,
      const std::string& plane_name,
      const std::optional<std::string>& expires_at = std::nullopt) const;
  std::string UtcNowSqlTimestamp() const;
  std::string SqlTimestampAfterSeconds(int seconds) const;
  std::string Trim(const std::string& value) const;
  std::optional<PendingWebAuthnFlow> LoadPendingWebAuthnFlow(const std::string& flow_id) const;
  void SavePendingWebAuthnFlow(const PendingWebAuthnFlow& flow) const;
  void ErasePendingWebAuthnFlow(const std::string& flow_id) const;

  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const {
    return BuildJsonResponse(status_code, payload, headers);
  }
  nlohmann::json build_user_payload(const naim::UserRecord& user) const {
    return BuildUserPayload(user);
  }
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  authenticate_controller_user_session(
      naim::ControllerStore& store,
      const HttpRequest& request) const {
    return AuthenticateControllerUserSession(store, request);
  }
  std::optional<naim::UserRecord> require_controller_admin_user(
      naim::ControllerStore& store,
      const HttpRequest& request) const {
    return RequireControllerAdminUser(store, request);
  }
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  authenticate_controller_service_account(
      naim::ControllerStore& store,
      const HttpRequest& request,
      const std::string& required_scope) const {
    return AuthenticateControllerServiceAccount(store, request, required_scope);
  }
  std::string resolve_webauthn_rp_id(const HttpRequest& request) const {
    return ResolveWebAuthnRpId(request);
  }
  std::string resolve_webauthn_origin(const HttpRequest& request) const {
    return ResolveWebAuthnOrigin(request);
  }
  const std::string& resolve_webauthn_rp_name() const {
    return ResolveWebAuthnRpName();
  }
  nlohmann::json run_webauthn_helper(
      const std::string& action,
      const nlohmann::json& payload) const {
    return RunWebAuthnHelper(action, payload);
  }
  std::string session_cookie_header(
      const std::string& token,
      const HttpRequest& request) const {
    return SessionCookieHeader(token, request);
  }
  std::string clear_session_cookie_header(const HttpRequest& request) const {
    return ClearSessionCookieHeader(request);
  }
  std::string create_controller_session(
      naim::ControllerStore& store,
      int user_id,
      const std::string& session_kind,
      const std::string& plane_name,
      const std::optional<std::string>& expires_at = std::nullopt) const {
    return CreateControllerSession(
        store, user_id, session_kind, plane_name, expires_at);
  }
  std::string utc_now_sql_timestamp() const {
    return UtcNowSqlTimestamp();
  }
  std::string sql_timestamp_after_seconds(int seconds) const {
    return SqlTimestampAfterSeconds(seconds);
  }
  std::string trim(const std::string& value) const {
    return Trim(value);
  }
  std::optional<PendingWebAuthnFlow> load_pending_webauthn_flow(
      const std::string& flow_id) const {
    return LoadPendingWebAuthnFlow(flow_id);
  }
  void save_pending_webauthn_flow(const PendingWebAuthnFlow& flow) const {
    SavePendingWebAuthnFlow(flow);
  }
  void erase_pending_webauthn_flow(const std::string& flow_id) const {
    ErasePendingWebAuthnFlow(flow_id);
  }

 private:
  AuthSupportService& auth_support_;
  const PublicLinks& links_;
  PublicAddress address_;
  naim::controller::AuthPayloadService auth_payload_service_;
};

}  // namespace naim::controller
