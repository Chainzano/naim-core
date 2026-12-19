#pragma once

#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_payload_service.h"
#include "naim/control/auth/auth_pending_flows.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

class AuthHttpSupport final {
 public:
  explicit AuthHttpSupport(AuthSupportService& auth_support);

  HttpResponse BuildJsonResponse(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  nlohmann::json BuildUserPayload(const naim::UserRecord& user) const;
  nlohmann::json BuildInvitePayload(const naim::RegistrationInviteRecord& invite) const;
  nlohmann::json BuildSshKeyPayload(const naim::UserSshKeyRecord& ssh_key) const;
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
  std::string ResolveWebAuthnRpName() const;
  std::string ResolvePublicBasePath() const;
  std::string BuildPublicPath(const std::string& path) const;
  std::string BuildRegistrationUrl(
      const HttpRequest& request,
      const std::string& token) const;
  nlohmann::json RunWebAuthnHelper(
      const std::string& action,
      const nlohmann::json& payload) const;
  std::string SessionCookieHeader(
      const std::string& token,
      const HttpRequest& request) const;
  std::string ClearSessionCookieHeader(const HttpRequest& request) const;
  bool IsSecureRequestTransport(const HttpRequest& request) const;
  std::string ResolveRequestRemoteAddress(const HttpRequest& request) const;
  LoginLinkRedeemLimiter& LoginLinkLimiter() const;
  std::string CreateControllerSession(
      naim::ControllerStore& store,
      int user_id,
      const std::string& session_kind,
      const std::string& plane_name,
      const std::optional<std::string>& expires_at = std::nullopt) const;
  std::string UtcNowSqlTimestamp() const;
  std::string SqlTimestampAfterSeconds(int seconds) const;
  std::string Trim(const std::string& value) const;
  std::string BuildSshChallengeMessage(
      const std::string& username,
      const std::string& plane_name,
      const std::string& challenge_token,
      const std::string& expires_at) const;
  std::string SanitizeTokenForPath(const std::string& value) const;
  std::string ComputeSshPublicKeyFingerprint(const std::string& public_key) const;
  bool VerifySshDetachedSignature(
      const std::string& username,
      const std::string& public_key,
      const std::string& message,
      const std::string& signature) const;
  std::optional<PendingWebAuthnFlow> LoadPendingWebAuthnFlow(const std::string& flow_id) const;
  void SavePendingWebAuthnFlow(const PendingWebAuthnFlow& flow) const;
  void ErasePendingWebAuthnFlow(const std::string& flow_id) const;
  std::optional<PendingSshChallenge> LoadPendingSshChallenge(
      const std::string& challenge_id) const;
  void SavePendingSshChallenge(const PendingSshChallenge& challenge) const;
  void ErasePendingSshChallenge(const std::string& challenge_id) const;

  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const {
    return BuildJsonResponse(status_code, payload, headers);
  }
  nlohmann::json build_user_payload(const naim::UserRecord& user) const {
    return BuildUserPayload(user);
  }
  nlohmann::json build_invite_payload(
      const naim::RegistrationInviteRecord& invite) const {
    return BuildInvitePayload(invite);
  }
  nlohmann::json build_ssh_key_payload(
      const naim::UserSshKeyRecord& ssh_key) const {
    return BuildSshKeyPayload(ssh_key);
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
  std::string resolve_webauthn_rp_name() const {
    return ResolveWebAuthnRpName();
  }
  std::string resolve_public_base_path() const {
    return ResolvePublicBasePath();
  }
  std::string build_public_path(const std::string& path) const {
    return BuildPublicPath(path);
  }
  std::string build_registration_url(
      const HttpRequest& request,
      const std::string& token) const {
    return BuildRegistrationUrl(request, token);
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
  std::string build_ssh_challenge_message(
      const std::string& username,
      const std::string& plane_name,
      const std::string& challenge_token,
      const std::string& expires_at) const {
    return BuildSshChallengeMessage(
        username,
        plane_name,
        challenge_token,
        expires_at);
  }
  std::string sanitize_token_for_path(const std::string& value) const {
    return SanitizeTokenForPath(value);
  }
  std::string compute_ssh_public_key_fingerprint(
      const std::string& public_key) const {
    return ComputeSshPublicKeyFingerprint(public_key);
  }
  bool verify_ssh_detached_signature(
      const std::string& username,
      const std::string& public_key,
      const std::string& message,
      const std::string& signature) const {
    return VerifySshDetachedSignature(username, public_key, message, signature);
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
  std::optional<PendingSshChallenge> load_pending_ssh_challenge(
      const std::string& challenge_id) const {
    return LoadPendingSshChallenge(challenge_id);
  }
  void save_pending_ssh_challenge(const PendingSshChallenge& challenge) const {
    SavePendingSshChallenge(challenge);
  }
  void erase_pending_ssh_challenge(const std::string& challenge_id) const {
    ErasePendingSshChallenge(challenge_id);
  }

 private:
  AuthSupportService& auth_support_;
  naim::controller::AuthPayloadService auth_payload_service_;
};
