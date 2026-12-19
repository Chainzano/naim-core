#include "naim/api/auth/auth_http_support.h"

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/http/http_message_support.h"
#include "naim/http/http_request_reader.h"

AuthHttpSupport::AuthHttpSupport(AuthSupportService& auth_support) : auth_support_(auth_support) {}

HttpResponse AuthHttpSupport::BuildJsonResponse(
    int status_code,
    const nlohmann::json& payload,
    const std::map<std::string, std::string>& headers) const {
  return naim::controller::HttpMessageSupport::BuildJsonResponse(
      status_code,
      payload,
      headers);
}

nlohmann::json AuthHttpSupport::BuildUserPayload(const naim::UserRecord& user) const {
  return auth_payload_service_.BuildUserPayload(user);
}

nlohmann::json AuthHttpSupport::BuildInvitePayload(
    const naim::RegistrationInviteRecord& invite) const {
  return auth_payload_service_.BuildInvitePayload(invite);
}

nlohmann::json AuthHttpSupport::BuildSshKeyPayload(
    const naim::UserSshKeyRecord& ssh_key) const {
  return auth_payload_service_.BuildSshKeyPayload(ssh_key);
}

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthHttpSupport::AuthenticateControllerUserSession(
    naim::ControllerStore& store,
    const HttpRequest& request) const {
  return auth_support_.AuthenticateControllerUserSession(
      store,
      naim::controller::AuthRequestCredentials::From(request),
      std::optional<std::string>("web"));
}

std::optional<naim::UserRecord> AuthHttpSupport::RequireControllerAdminUser(
    naim::ControllerStore& store,
    const HttpRequest& request) const {
  return auth_support_.RequireControllerAdminUser(store, naim::controller::AuthRequestCredentials::From(request));
}

void AuthHttpSupport::RevokeControllerSession(
    naim::ControllerStore& store,
    const HttpRequest& request) const {
  auth_support_.RevokeControllerSession(store, naim::controller::AuthRequestCredentials::From(request));
}

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthHttpSupport::AuthenticateControllerServiceAccount(
    naim::ControllerStore& store, const HttpRequest& request,
    const std::string& required_scope) const {
  return auth_support_.AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(request),
                                                             required_scope);
}

std::string AuthHttpSupport::ResolveWebAuthnRpId(const HttpRequest& request) const {
  return naim::controller::HttpRequestReader::WebAuthnRpId(request);
}

std::string AuthHttpSupport::ResolveWebAuthnOrigin(const HttpRequest& request) const {
  return naim::controller::HttpRequestReader::WebAuthnOrigin(request);
}

bool AuthHttpSupport::IsSameOriginRequest(const HttpRequest& request) const {
  const auto origin = request.headers.find("origin");
  if (origin != request.headers.end() && origin->second != ResolveWebAuthnOrigin(request)) {
    return false;
  }
  const auto type = request.headers.find("content-type");
  return request.method != "POST" ||
         (type != request.headers.end() && type->second.starts_with("application/json"));
}

std::string AuthHttpSupport::ResolveWebAuthnRpName() const {
  return auth_support_.ResolveWebAuthnRpName();
}

std::string AuthHttpSupport::ResolvePublicBasePath() const {
  return auth_support_.ResolvePublicBasePath();
}

std::string AuthHttpSupport::BuildPublicPath(const std::string& path) const {
  return auth_support_.BuildPublicPath(path);
}

std::string AuthHttpSupport::BuildRegistrationUrl(
    const HttpRequest& request,
    const std::string& token) const {
  return naim::controller::HttpRequestReader::WebAuthnOrigin(request) + auth_support_.BuildPublicPath("/register/" + token);
}

nlohmann::json AuthHttpSupport::RunWebAuthnHelper(
    const std::string& action,
    const nlohmann::json& payload) const {
  return auth_support_.RunWebAuthnHelper(action, payload);
}

std::string AuthHttpSupport::SessionCookieHeader(
    const std::string& token,
    const HttpRequest& request) const {
  return naim::controller::HttpRequestReader::SessionCookieHeader(token, request, auth_support_.ResolvePublicBasePath());
}

std::string AuthHttpSupport::ClearSessionCookieHeader(const HttpRequest& request) const {
  return naim::controller::HttpRequestReader::ClearSessionCookieHeader(request, auth_support_.ResolvePublicBasePath());
}

bool AuthHttpSupport::IsSecureRequestTransport(const HttpRequest& request) const {
  return naim::controller::HttpRequestReader::IsSecureTransport(request);
}

std::string AuthHttpSupport::ResolveRequestRemoteAddress(
    const HttpRequest& request) const {
  return naim::controller::HttpRequestReader::RemoteAddress(request);
}

LoginLinkRedeemLimiter& AuthHttpSupport::LoginLinkLimiter() const {
  return auth_support_.LoginLinkLimiter();
}

std::string AuthHttpSupport::CreateControllerSession(
    naim::ControllerStore& store,
    int user_id,
    const std::string& session_kind,
    const std::string& plane_name,
    const std::optional<std::string>& expires_at) const {
  return auth_support_.CreateControllerSession(
      store, user_id, session_kind, plane_name, expires_at);
}

std::string AuthHttpSupport::UtcNowSqlTimestamp() const {
  return naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
}

std::string AuthHttpSupport::SqlTimestampAfterSeconds(int seconds) const {
  return naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(seconds);
}

std::string AuthHttpSupport::Trim(const std::string& value) const {
  return naim::controller::composition_support::Trim(value);
}

std::string AuthHttpSupport::BuildSshChallengeMessage(
    const std::string& username,
    const std::string& plane_name,
    const std::string& challenge_token,
    const std::string& expires_at) const {
  return auth_support_.BuildSshChallengeMessage(
      username,
      plane_name,
      challenge_token,
      expires_at);
}

std::string AuthHttpSupport::SanitizeTokenForPath(const std::string& value) const {
  return auth_support_.SanitizeTokenForPath(value);
}

std::string AuthHttpSupport::ComputeSshPublicKeyFingerprint(
    const std::string& public_key) const {
  return auth_support_.ComputeSshPublicKeyFingerprint(public_key);
}

bool AuthHttpSupport::VerifySshDetachedSignature(
    const std::string& username,
    const std::string& public_key,
    const std::string& message,
    const std::string& signature) const {
  return auth_support_.VerifySshDetachedSignature(username, public_key, message, signature);
}

std::optional<PendingWebAuthnFlow> AuthHttpSupport::LoadPendingWebAuthnFlow(
    const std::string& flow_id) const {
  return auth_support_.LoadPendingWebAuthnFlow(flow_id);
}

void AuthHttpSupport::SavePendingWebAuthnFlow(const PendingWebAuthnFlow& flow) const {
  auth_support_.SavePendingWebAuthnFlow(flow);
}

void AuthHttpSupport::ErasePendingWebAuthnFlow(const std::string& flow_id) const {
  auth_support_.ErasePendingWebAuthnFlow(flow_id);
}

std::optional<PendingSshChallenge> AuthHttpSupport::LoadPendingSshChallenge(
    const std::string& challenge_id) const {
  return auth_support_.LoadPendingSshChallenge(challenge_id);
}

void AuthHttpSupport::SavePendingSshChallenge(const PendingSshChallenge& challenge) const {
  auth_support_.SavePendingSshChallenge(challenge);
}

void AuthHttpSupport::ErasePendingSshChallenge(const std::string& challenge_id) const {
  auth_support_.ErasePendingSshChallenge(challenge_id);
}
