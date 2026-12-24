#include "naim/api/auth/auth_http_service.h"

#include <algorithm>
#include <ranges>
#include <stdexcept>
#include <utility>

#include "naim/api/auth/cli_session_http_service.h"
#include "naim/api/auth/credential_admin_http_service.h"
#include "naim/api/auth/login_link_http_service.h"
#include "naim/api/auth/user_admin_http_service.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/auth/access_keys.h"
#include "naim/control/auth/first_administrator.h"
#include "naim/control/auth/installation_grants.h"
#include "naim/control/auth/login_links.h"
#include "naim/control/auth/plane_ssh_sign_in.h"
#include "naim/control/auth/registration_invites.h"
#include "naim/control/auth/secured_connections.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/auth/user_accounts.h"
#include "naim/control/auth/user_ssh_keys.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/http/http_message_support.h"
#include "naim/http/public_address.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

const std::map<std::string, std::string> kNoStore{{"Cache-Control", "no-store"}};

std::optional<HttpResponse> CheckBootstrapRequest(const AuthHttpSupport &support,
                                                  const HttpRequest &request) {
  if (request.method != "POST") {
    return support.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  if (!PublicAddress::IsDirectLoopbackRequest(request)) {
    return support.build_json_response(
        403, json{{"status", "forbidden"},
                  {"message", "Create the first administrator directly on the controller."}},
        kNoStore);
  }
  return std::nullopt;
}

bool ParseOptionalBooleanField(const json &body, const char *key,
                               bool default_value) {
  if (!body.contains(key) || body.at(key).is_null()) {
    return default_value;
  }
  if (!body.at(key).is_boolean()) {
    throw std::invalid_argument(std::string(key) + " must be a boolean");
  }
  return body.at(key).get<bool>();
}

std::string FormatAuthApiUtcTimestamp(const std::string &value) {
  return naim::controller::ControllerTimeSupport::FormatApiUtcTimestamp(value);
}

std::optional<std::string> BearerToken(const HttpRequest &request) {
  const auto found = request.headers.find("authorization");
  if (found == request.headers.end() || !found->second.starts_with("Bearer "))
    return std::nullopt;
  const auto token = found->second.substr(7);
  return token.empty() ? std::nullopt : std::optional(token);
}

// Empty when the query does not have the value.
std::optional<std::string> FindQueryText(const HttpRequest &request, const std::string &key) {
  const auto found = request.query_params.find(key);
  return found == request.query_params.end() || found->second.empty()
             ? std::nullopt
             : std::optional(found->second);
}

} // namespace

AuthHttpService::AuthHttpService(AuthHttpSupport support)
    : support_(std::move(support)) {}

std::optional<HttpResponse>
AuthHttpService::HandleRequest(const std::string &db_path,
                               const naim::controller::RoutedRequest &request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"access.state", &AuthHttpService::HandleState},
      {"access.me", &AuthHttpService::HandleMe},
      {"access.key.status", &AuthHttpService::HandleServiceAccountStatus},
      {"access.logout", &AuthHttpService::HandleLogout},
      {"sign-in.bootstrap.begin", &AuthHttpService::HandleBootstrapBegin},
      {"sign-in.bootstrap.finish", &AuthHttpService::HandleBootstrapFinish},
      {"sign-in.login.begin", &AuthHttpService::HandleLoginBegin},
      {"sign-in.login.finish", &AuthHttpService::HandleLoginFinish},
      {"sign-in.register.begin", &AuthHttpService::HandleRegisterBegin},
      {"sign-in.register.finish", &AuthHttpService::HandleRegisterFinish},
      {"access.invites.list", &AuthHttpService::HandleInvites},
      {"access.invites.create", &AuthHttpService::HandleInvites},
      {"access.ssh-keys.list", &AuthHttpService::HandleSshKeys},
      {"access.ssh-keys.add", &AuthHttpService::HandleSshKeys},
      {"sign-in.ssh.challenge", &AuthHttpService::HandleSshChallenge},
      {"sign-in.ssh.verify", &AuthHttpService::HandleSshVerify},
      {"keys.access.list", &AuthHttpService::HandleServiceAccounts},
      {"keys.access.create", &AuthHttpService::HandleServiceAccounts},
      {"installer.grant.exchange", &AuthHttpService::HandleInstallationGrantExchange},
      {"keys.grants.audit", &AuthHttpService::HandleInstallationGrantAudit},
      {"keys.grants.list", &AuthHttpService::HandleInstallationGrants},
      {"keys.grants.create", &AuthHttpService::HandleInstallationGrants},
      {"access.connections.list", &AuthHttpService::HandleUserStorage},
      {"access.connections.create", &AuthHttpService::HandleUserStorage},
      {"access.connections.log", &AuthHttpService::HandleUserStorageAuthLog},
  };
  static const naim::controller::RouteActions<ItemAction> item_actions{
      {"sign-in.invite", &AuthHttpService::HandleInviteLookup},
      {"access.invites.revoke", &AuthHttpService::HandleInviteDelete},
      {"access.ssh-keys.delete", &AuthHttpService::HandleSshKeyDelete},
      {"keys.access.rotate", &AuthHttpService::HandleServiceAccountRotate},
      {"keys.access.revoke", &AuthHttpService::HandleServiceAccountRevoke},
      {"installer.grant.acknowledge", &AuthHttpService::HandleInstallationGrantAck},
      {"keys.grants.revoke", &AuthHttpService::HandleInstallationGrantRevoke},
      {"access.connections.update", &AuthHttpService::HandleUserStorageItem},
      {"access.connections.revoke", &AuthHttpService::HandleUserStorageItem},
  };
  const LoginLinkHttpService login_links(support_);
  if (auto restricted = login_links.RestrictLinkSession(db_path, request)) {
    return restricted;
  }
  if (auto response = login_links.HandleRequest(db_path, request)) {
    return response;
  }
  const CliSessionHttpService cli_sessions(support_);
  if (auto response = cli_sessions.HandleRequest(db_path, request)) {
    return response;
  }
  if (const auto *action = actions.FindPath(request)) {
    return (this->**action)(db_path, request.http());
  }
  if (const auto *action = item_actions.FindPath(request)) {
    return (this->**action)(db_path, request.http(), request.arguments().begin()->second);
  }
  if (auto response = CredentialAdminHttpService(support_).HandleRequest(db_path, request)) {
    return response;
  }
  return UserAdminHttpService(support_).HandleRequest(db_path, request);
}

HttpResponse AuthHttpService::Answer(const naim::controller::ServiceResult &result,
                                     const std::map<std::string, std::string> &done_headers) const {
  const int code = naim::controller::ServiceOutcomeCode::Of(result.outcome);
  return support_.build_json_response(code, result.payload,
                                      code < 300 ? done_headers
                                                 : std::map<std::string, std::string>{});
}

AuditActor AuthHttpService::Installer(const HttpRequest &request) const {
  return {0, support_.ResolveRequestRemoteAddress(request)};
}

HttpResponse AuthHttpService::HandleInstallationGrants(
    const std::string &db_path, const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto admin = support_.AuthenticateAdministrator(store, request);
    if (!admin.has_value())
      return support_.build_json_response(403, json{{"status", "forbidden"}}, {});
    if (request.method == "GET") {
      return support_.build_json_response(200, {{"items", InstallationGrants(store).List()}}, {});
    }
    if (request.method != "POST")
      return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
    return Answer(InstallationGrants(store).Create(HttpMessageSupport::ParseJsonBody(request),
                                                   *admin),
                  kNoStore);
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400, {{"status", "installation_grant_failed"}, {"message", error.what()}}, {});
  }
}

HttpResponse AuthHttpService::HandleInstallationGrantExchange(
    const std::string &db_path, const HttpRequest &request) const {
  if (request.method != "POST")
    return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    InstallationGrants grants(store);
    const auto installer = Installer(request);
    const auto grant = grants.Open(BearerToken(request), installer);
    if (!grant.has_value())
      return Answer(grant.error());
    return Answer(grants.Exchange(*grant, HttpMessageSupport::ParseJsonBody(request),
                                  installer),
                  kNoStore);
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400, {{"status", "installation_grant_exchange_failed"}, {"message", error.what()}}, {});
  }
}

HttpResponse AuthHttpService::HandleInstallationGrantAck(
    const std::string &db_path, const HttpRequest &request,
    const std::string &id) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (request.method != "POST") {
      if (!support_.require_controller_admin_user(store, request).has_value())
        return support_.build_json_response(403, {{"status", "forbidden"}}, {});
      return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
    }
    return Answer(InstallationGrants(store).Acknowledge(
        id, BearerToken(request), HttpMessageSupport::ParseJsonBody(request), Installer(request)));
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400, {{"status", "installation_grant_item_failed"}, {"message", error.what()}}, {});
  }
}

HttpResponse AuthHttpService::HandleInstallationGrantRevoke(
    const std::string &db_path, const HttpRequest &request,
    const std::string &id) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto admin = support_.AuthenticateAdministrator(store, request);
    if (!admin.has_value())
      return support_.build_json_response(403, {{"status", "forbidden"}}, {});
    if (request.method != "DELETE")
      return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
    return Answer(InstallationGrants(store).Revoke(id, *admin));
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400, {{"status", "installation_grant_item_failed"}, {"message", error.what()}}, {});
  }
}

HttpResponse AuthHttpService::HandleInstallationGrantAudit(
    const std::string &db_path, const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!support_.require_controller_admin_user(store, request).has_value())
      return support_.build_json_response(403, {{"status", "forbidden"}}, {});
    if (request.method != "GET")
      return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
    return support_.build_json_response(200, {{"items", InstallationGrants(store).AuditLog()}}, {});
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400, {{"status", "installation_grant_audit_failed"}, {"message", error.what()}}, {});
  }
}

HttpResponse
AuthHttpService::HandleServiceAccounts(const std::string &db_path,
                                       const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto actor = support_.AuthenticateAdministrator(store, request);
    // A service key can list accounts. Only an administrator can issue or replace a key.
    if (!actor && !(request.method == "GET" &&
                    support_.authenticate_controller_service_account(
                        store, request, "service-accounts:write")))
      return support_.build_json_response(403, json{{"status", "forbidden"}},
                                          {});
    if (request.method == "GET") {
      return support_.build_json_response(
          200, json{{"items", AccessKeys(store).List()}}, {});
    }
    if (request.method != "POST")
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    return Answer(AccessKeys(store).Create(HttpMessageSupport::ParseJsonBody(request), *actor),
                  kNoStore);
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400,
        json{{"status", "service_account_failed"}, {"message", error.what()}},
        {});
  }
}

std::expected<AuditActor, HttpResponse> AuthHttpService::AuthorizeServiceAccountChange(
    naim::ControllerStore &store, const HttpRequest &request,
    const std::string &id) const {
  auto admin = support_.AuthenticateAdministrator(store, request);
  if (!admin.has_value())
    return std::unexpected(
        support_.build_json_response(403, json{{"status", "forbidden"}}, {}));
  if (!store.LoadServiceAccountById(id).has_value())
    return std::unexpected(
        support_.build_json_response(404, json{{"status", "not_found"}}, {}));
  return *std::move(admin);
}

HttpResponse AuthHttpService::HandleServiceAccountRotate(
    const std::string &db_path, const HttpRequest &request,
    const std::string &id) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto actor = AuthorizeServiceAccountChange(store, request, id);
    if (!actor.has_value()) {
      return actor.error();
    }
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return Answer(AccessKeys(store).Rotate(id, *actor), kNoStore);
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400,
        json{{"status", "service_account_failed"}, {"message", error.what()}},
        {});
  }
}

HttpResponse AuthHttpService::HandleServiceAccountRevoke(
    const std::string &db_path, const HttpRequest &request,
    const std::string &id) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto actor = AuthorizeServiceAccountChange(store, request, id);
    if (!actor.has_value()) {
      return actor.error();
    }
    if (request.method != "DELETE") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return Answer(AccessKeys(store).RevokeById(id, *actor));
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400,
        json{{"status", "service_account_failed"}, {"message", error.what()}},
        {});
  }
}

HttpResponse AuthHttpService::HandleState(const std::string &db_path,
                                          const HttpRequest &request) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session =
        support_.authenticate_controller_user_session(store, request);
    return support_.build_json_response(
        200,
        json{
            {"service", "naim-controller"},
            {"setup_required", FirstAdministrator(store).IsNeeded()},
            {"authenticated", session.has_value()},
            {"user", session.has_value()
                         ? support_.build_user_payload(session->first)
                         : json(nullptr)},
            {"login_link", session.has_value()
                               ? LoginLinks::SessionPayload(
                                     session->first, session->second)
                               : json(nullptr)},
            {"rp_id", support_.resolve_webauthn_rp_id(request)},
            {"origin", support_.resolve_webauthn_origin(request)},
        },
        {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse AuthHttpService::HandleServiceAccountStatus(
    const std::string &db_path, const HttpRequest &request) const {
  const auto respond = [&](int status, const json &body) {
    // This credential contract does not include ambient request metadata.
    return HttpResponse{status, "application/json", body.dump(),
                        {{"Cache-Control", "no-store"}}};
  };
  if (request.method != "GET") {
    return respond(405, {{"status", "method_not_allowed"}});
  }
  if (!request.body.empty() || !request.query_params.empty()) {
    return respond(400, {{"status", "invalid_request"}});
  }
  const auto authorization = request.headers.find("authorization");
  if (authorization == request.headers.end()) {
    return respond(401, {{"status", "unauthorized"}});
  }
  const auto separator = authorization->second.find(' ');
  if (separator == std::string::npos) {
    return respond(401, {{"status", "unauthorized"}});
  }
  auto scheme = authorization->second.substr(0, separator);
  std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                 [](unsigned char value) {
                   return static_cast<char>(std::tolower(value));
                 });
  const auto token = support_.trim(authorization->second.substr(separator + 1));
  // This endpoint has no user-session, cookie or legacy-header fallback.
  if (scheme != "bearer" || !naim::controller::IsAccessKeyToken(token)) {
    return respond(401, {{"status", "unauthorized"}});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto account = store.LoadActiveServiceAccountByTokenHash(
        naim::ComputeSha256Hex(token));
    if (!account.has_value()) {
      return respond(401, {{"status", "unauthorized"}});
    }
    const auto scopes = json::parse(account->scopes_json, nullptr, false);
    if (!scopes.is_array() ||
        !std::ranges::all_of(scopes, [](const json &scope) {
          return scope.is_string();
        })) {
      return respond(500, {{"status", "service_account_unavailable"}});
    }
    return respond(200, {{"service_account",
                          {{"id", account->id},
                           {"plane_name", account->plane_name},
                           {"scopes", scopes},
                           {"expires_at",
                            FormatAuthApiUtcTimestamp(account->expires_at)}}}});
  } catch (const std::exception &) {
    return respond(500, {{"status", "service_account_unavailable"}});
  }
}

HttpResponse AuthHttpService::HandleMe(const std::string &db_path,
                                       const HttpRequest &request) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session =
        support_.authenticate_controller_user_session(store, request);
    if (!session.has_value()) {
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "authentication required"}},
          {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
    }
    return support_.build_json_response(
        200, json{{"user", support_.build_user_payload(session->first)}}, {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse AuthHttpService::HandleLogout(const std::string &db_path,
                                          const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    support_.RevokeControllerSession(store, request);
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
  return support_.build_json_response(
      200, json{{"status", "logged_out"}},
      {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
}

HttpResponse
AuthHttpService::HandleBootstrapBegin(const std::string &db_path,
                                      const HttpRequest &request) const {
  if (auto refusal = CheckBootstrapRequest(support_, request)) {
    return *refusal;
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string username =
        support_.trim(body.value("username", std::string{}));
    if (username.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"}, {"message", "username is required"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!FirstAdministrator(store).IsNeeded()) {
      return support_.build_json_response(
          409,
          json{
              {"status", "conflict"},
              {"message",
               "bootstrap is only available before the first user is created"}},
          {});
    }
    const std::string flow_id = naim::RandomTokenBase64(24);
    const std::string challenge = naim::RandomTokenBase64(32);
    const PendingWebAuthnFlow flow{
        flow_id,
        "bootstrap",
        username,
        "",
        0,
        challenge,
        support_.resolve_webauthn_rp_id(request),
        support_.resolve_webauthn_origin(request),
        support_.sql_timestamp_after_seconds(5 * 60),
    };
    const json options = support_.run_webauthn_helper(
        "generate-registration-options",
        json{{"rpName", support_.resolve_webauthn_rp_name()},
             {"rpID", flow.rp_id},
             {"userName", username},
             {"challenge", challenge}});
    support_.save_pending_webauthn_flow(flow);
    return support_.build_json_response(200,
                                        json{{"flow_id", flow_id},
                                             {"expires_at", flow.expires_at},
                                             {"options", options}},
                                        {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleBootstrapFinish(const std::string &db_path,
                                       const HttpRequest &request) const {
  if (auto refusal = CheckBootstrapRequest(support_, request)) {
    return *refusal;
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string flow_id = body.value("flow_id", std::string{});
    if (flow_id.empty() || !body.contains("response")) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "flow_id and response are required"}},
          {});
    }
    const auto flow = support_.load_pending_webauthn_flow(flow_id);
    if (!flow.has_value() || flow->flow_kind != "bootstrap" ||
        flow->expires_at < support_.utc_now_sql_timestamp()) {
      return support_.build_json_response(
          410,
          json{{"status", "expired"},
               {"message", "bootstrap flow is missing or expired"}},
          {});
    }
    const json verification = support_.run_webauthn_helper(
        "verify-registration", json{{"response", body.at("response")},
                                    {"expectedChallenge", flow->challenge},
                                    {"expectedOrigin", flow->origin},
                                    {"expectedRPID", flow->rp_id}});
    if (!verification.value("verified", false)) {
      return support_.build_json_response(
          403,
          json{{"status", "forbidden"},
               {"message", "WebAuthn registration verification failed"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto user = FirstAdministrator(store).CreateWithPasskey(
        flow->username, verification.at("registrationInfo"));
    const std::string session_token =
        support_.create_controller_session(store, user.id, "web", "");
    support_.erase_pending_webauthn_flow(flow_id);
    return support_.build_json_response(
        200, json{{"user", support_.build_user_payload(user)}},
        {{"Set-Cookie",
          support_.session_cookie_header(session_token, request)}});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleLoginBegin(const std::string &db_path,
                                  const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string username =
        support_.trim(body.value("username", std::string{}));
    if (username.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"}, {"message", "username is required"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto user = store.LoadUserByUsername(username);
    if (!user.has_value()) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "user not found"}},
          {});
    }
    if (user->disabled) {
      return support_.build_json_response(
          403, json{{"status", "user_disabled"}, {"message", "user is disabled"}},
          {});
    }
    const auto credentials = store.LoadWebAuthnCredentialsForUser(user->id);
    if (credentials.empty()) {
      return support_.build_json_response(
          409,
          json{{"status", "conflict"},
               {"message", "user has no registered WebAuthn credentials"}},
          {});
    }
    json allow_credentials = json::array();
    for (const auto &credential : credentials) {
      json transports = json::array();
      try {
        transports = credential.transports_json.empty()
                         ? json::array()
                         : json::parse(credential.transports_json);
      } catch (...) {
        transports = json::array();
      }
      allow_credentials.push_back(
          json{{"id", credential.credential_id}, {"transports", transports}});
    }
    const std::string flow_id = naim::RandomTokenBase64(24);
    const std::string challenge = naim::RandomTokenBase64(32);
    const PendingWebAuthnFlow flow{
        flow_id,
        "login",
        username,
        "",
        user->id,
        challenge,
        support_.resolve_webauthn_rp_id(request),
        support_.resolve_webauthn_origin(request),
        support_.sql_timestamp_after_seconds(5 * 60),
    };
    const json options = support_.run_webauthn_helper(
        "generate-authentication-options",
        json{{"rpID", flow.rp_id},
             {"challenge", challenge},
             {"allowCredentials", allow_credentials}});
    support_.save_pending_webauthn_flow(flow);
    return support_.build_json_response(200,
                                        json{{"flow_id", flow_id},
                                             {"expires_at", flow.expires_at},
                                             {"options", options}},
                                        {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleLoginFinish(const std::string &db_path,
                                   const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string flow_id = body.value("flow_id", std::string{});
    if (flow_id.empty() || !body.contains("response")) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "flow_id and response are required"}},
          {});
    }
    const auto flow = support_.load_pending_webauthn_flow(flow_id);
    if (!flow.has_value() || flow->flow_kind != "login" ||
        flow->expires_at < support_.utc_now_sql_timestamp()) {
      return support_.build_json_response(
          410,
          json{{"status", "expired"},
               {"message", "login flow is missing or expired"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const std::string credential_id =
        body.at("response").value("id", std::string{});
    const auto credential = store.LoadWebAuthnCredentialById(credential_id);
    if (!credential.has_value() || credential->user_id != flow->user_id) {
      return support_.build_json_response(
          403,
          json{{"status", "forbidden"},
               {"message", "credential is not registered for this user"}},
          {});
    }
    const json verification = support_.run_webauthn_helper(
        "verify-authentication",
        json{
            {"response", body.at("response")},
            {"expectedChallenge", flow->challenge},
            {"expectedOrigin", flow->origin},
            {"expectedRPID", flow->rp_id},
            {"credential",
             {
                 {"id", credential->credential_id},
                 {"publicKey", credential->public_key},
                 {"counter", credential->counter},
                 {"transports", credential->transports_json.empty()
                                    ? json::array()
                                    : json::parse(credential->transports_json)},
             }},
        });
    if (!verification.value("verified", false)) {
      return support_.build_json_response(
          403,
          json{{"status", "forbidden"},
               {"message", "Passkey verification failed. Try another passkey or "
                           "use account recovery."}},
          {});
    }
    const json auth_info = verification.at("authenticationInfo");
    store.UpdateWebAuthnCredentialCounter(
        credential->credential_id,
        static_cast<std::uint32_t>(
            auth_info.value("newCounter", credential->counter)),
        support_.utc_now_sql_timestamp());
    const auto user = store.LoadUserById(flow->user_id);
    if (!user.has_value()) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "user not found"}},
          {});
    }
    if (user->disabled) {
      return support_.build_json_response(
          403, json{{"status", "user_disabled"}, {"message", "user is disabled"}},
          {});
    }
    const std::string session_token =
        support_.create_controller_session(store, user->id, "web", "");
    support_.erase_pending_webauthn_flow(flow_id);
    return support_.build_json_response(
        200, json{{"user", support_.build_user_payload(*user)}},
        {{"Set-Cookie",
          support_.session_cookie_header(session_token, request)}});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleInviteLookup(const std::string &db_path,
                                    const HttpRequest &request,
                                    const std::string &token) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto invite = RegistrationInvites(store, support_.links()).Read(token);
    return support_.build_json_response(
        invite.has_value() ? 200 : 404,
        json{{"valid", invite.has_value()}, {"invite", invite.value_or(json(nullptr))}}, {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleRegisterBegin(const std::string &db_path,
                                     const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    naim::ControllerStore store(db_path);
    store.Initialize();
    const std::string invite_token = body.value("invite_token", std::string{});
    const std::string username = support_.trim(body.value("username", std::string{}));
    const auto account = RegistrationInvites(store, support_.links()).Open(invite_token, username);
    if (!account.has_value()) {
      return Answer(account.error());
    }
    const std::string flow_id = naim::RandomTokenBase64(24);
    const std::string challenge = naim::RandomTokenBase64(32);
    const PendingWebAuthnFlow flow{
        flow_id,
        account->recovered_user_id > 0 ? "recover" : "register",
        account->username,
        account->token_hash,
        account->recovered_user_id,
        challenge,
        support_.resolve_webauthn_rp_id(request),
        support_.resolve_webauthn_origin(request),
        support_.sql_timestamp_after_seconds(5 * 60),
    };
    const json options = support_.run_webauthn_helper(
        "generate-registration-options",
        json{{"rpName", support_.resolve_webauthn_rp_name()},
             {"rpID", flow.rp_id},
             {"userName", flow.username},
             {"challenge", challenge}});
    support_.save_pending_webauthn_flow(flow);
    return support_.build_json_response(200,
                                        json{{"flow_id", flow_id},
                                             {"expires_at", flow.expires_at},
                                             {"options", options}},
                                        {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleRegisterFinish(const std::string &db_path,
                                      const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string flow_id = body.value("flow_id", std::string{});
    if (flow_id.empty() || !body.contains("response")) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "flow_id and response are required"}},
          {});
    }
    const auto flow = support_.load_pending_webauthn_flow(flow_id);
    if (!flow.has_value() ||
        (flow->flow_kind != "register" && flow->flow_kind != "recover") ||
        flow->expires_at < support_.utc_now_sql_timestamp()) {
      return support_.build_json_response(
          410,
          json{{"status", "expired"},
               {"message", "registration flow is missing or expired"}},
          {});
    }
    const json verification = support_.run_webauthn_helper(
        "verify-registration", json{{"response", body.at("response")},
                                    {"expectedChallenge", flow->challenge},
                                    {"expectedOrigin", flow->origin},
                                    {"expectedRPID", flow->rp_id}});
    if (!verification.value("verified", false)) {
      return support_.build_json_response(
          403,
          json{{"status", "forbidden"},
               {"message", "WebAuthn registration verification failed"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto user = RegistrationInvites(store, support_.links()).Accept(
        {flow->invite_token_hash, flow->username, flow->user_id},
        UserAccounts::Passkey(verification.at("registrationInfo")));
    if (!user.has_value()) {
      return support_.build_json_response(
          410,
          json{{"status", "expired"},
               {"message", "the invitation or credential is no longer available"}},
          {});
    }
    const std::string session_token =
        support_.create_controller_session(store, user->id, "web", "");
    support_.erase_pending_webauthn_flow(flow_id);
    return support_.build_json_response(
        200, json{{"user", support_.build_user_payload(*user)}},
        {{"Set-Cookie",
          support_.session_cookie_header(session_token, request)}});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse AuthHttpService::HandleInvites(const std::string &db_path,
                                            const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto admin = support_.require_controller_admin_user(store, request);
    if (!admin.has_value()) {
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "admin session is required"}},
          {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
    }
    if (request.method == "GET") {
      // Only the token hash is stored, so the list has no registration links.
      return support_.build_json_response(
          200, json{{"items", RegistrationInvites(store, support_.links()).List()}}, {});
    }
    if (request.method == "POST") {
      RegistrationInvites invites(store, support_.links());
      return support_.build_json_response(
          200, json{{"invite", invites.Payload(invites.Create(admin->id))},
                    {"token_visible_once", true}},
          {{"Cache-Control", "no-store"}});
    }
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse
AuthHttpService::HandleInviteDelete(const std::string &db_path,
                                    const HttpRequest &request,
                                    const std::string &invite_id_text) const {
  if (request.method != "DELETE") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto admin = support_.require_controller_admin_user(store, request);
    if (!admin.has_value()) {
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "admin session is required"}},
          {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
    }
    return Answer(RegistrationInvites(store, support_.links()).Revoke(std::stoi(invite_id_text)));
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse AuthHttpService::HandleSshKeys(const std::string &db_path,
                                            const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session =
        support_.authenticate_controller_user_session(store, request);
    if (!session.has_value()) {
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "authentication required"}},
          {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
    }
    if (request.method == "GET") {
      return support_.build_json_response(
          200, json{{"items", UserSshKeys(store).List(session->first.id)}}, {});
    }
    if (request.method == "POST") {
      const json body = HttpMessageSupport::ParseJsonBody(request);
      const std::string public_key =
          support_.trim(body.value("public_key", std::string{}));
      if (public_key.empty()) {
        return support_.build_json_response(
            400,
            json{{"status", "bad_request"},
                 {"message", "public_key is required"}},
            {});
      }
      const auto key = UserSshKeys::Make(
          support_.trim(body.value("label", std::string{})), public_key);
      return support_.build_json_response(
          200, json{{"ssh_key", UserSshKeys(store).Add(session->first.id, key)}}, {});
    }
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleSshKeyDelete(const std::string &db_path,
                                    const HttpRequest &request,
                                    const std::string &ssh_key_id_text) const {
  if (request.method != "DELETE") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session =
        support_.authenticate_controller_user_session(store, request);
    if (!session.has_value()) {
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "authentication required"}},
          {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
    }
    return Answer(UserSshKeys(store).Revoke(session->first.id, std::stoi(ssh_key_id_text)));
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse
AuthHttpService::HandleUserStorage(const std::string &db_path,
                                   const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!support_.require_controller_admin_user(store, request).has_value()) {
      return RefuseWithoutAdministrator();
    }
    SecuredConnections connections(store);
    if (request.method == "GET") {
      const auto include_revoked = FindQueryText(request, "include_revoked");
      return support_.build_json_response(
          200,
          json{{"items", connections.List(FindQueryText(request, "search"),
                                          include_revoked == "true")}},
          {});
    }
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return Answer(connections.Create(HttpMessageSupport::ParseJsonBody(request)));
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleUserStorageItem(const std::string &db_path,
                                       const HttpRequest &request,
                                       const std::string &user_id) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!support_.require_controller_admin_user(store, request).has_value()) {
      return RefuseWithoutAdministrator();
    }
    const auto user = store.LoadActiveSecuredConnectionUser(user_id);
    if (!user.has_value()) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "user not found"}},
          {});
    }
    SecuredConnections connections(store);
    if (request.method == "DELETE") {
      return Answer(connections.Revoke(*user));
    }
    if (request.method != "PATCH") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return Answer(connections.Change(*user, HttpMessageSupport::ParseJsonBody(request)));
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleUserStorageAuthLog(const std::string &db_path,
                                          const HttpRequest &request) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!support_.require_controller_admin_user(store, request).has_value()) {
      return RefuseWithoutAdministrator();
    }
    const auto limit = FindQueryText(request, "limit");
    return support_.build_json_response(
        200,
        json{{"items", SecuredConnections(store).Log(
                           FindQueryText(request, "plane_name"), FindQueryText(request, "user_id"),
                           limit.has_value() ? std::stoi(*limit) : 100)}},
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse AuthHttpService::RefuseWithoutAdministrator() const {
  return support_.build_json_response(
      401,
      json{{"status", "unauthorized"},
           {"message", "admin authentication required"}},
      {});
}

SignInCaller AuthHttpService::PlaneSignInCaller(const HttpRequest &request) const {
  return {support_.ResolveRequestRemoteAddress(request),
          support_.IsSecureRequestTransport(request)};
}

HttpResponse
AuthHttpService::HandleSshChallenge(const std::string &db_path,
                                    const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    naim::ControllerStore store(db_path);
    store.Initialize();
    return Answer(PlaneSshSignIn(store, support_.auth_support())
                      .Challenge(body, PlaneSignInCaller(request)));
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

HttpResponse
AuthHttpService::HandleSshVerify(const std::string &db_path,
                                 const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    const std::string challenge_id = body.value("challenge_id", std::string{});
    const std::string signature = body.value("signature", std::string{});
    const bool issue_cookie =
        ParseOptionalBooleanField(body, "issue_cookie", false);
    const bool include_token =
        ParseOptionalBooleanField(body, "include_token", !issue_cookie);
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session = PlaneSshSignIn(store, support_.auth_support())
                             .Verify(challenge_id, signature, PlaneSignInCaller(request));
    if (!session.has_value()) {
      return Answer(session.error());
    }
    json payload{
        {"plane_name", session->plane_name},
        {"expires_at", FormatAuthApiUtcTimestamp(session->expires_at)},
        {"session_kind", session->kind},
    };
    std::map<std::string, std::string> headers;
    if (issue_cookie) {
      payload["issued_cookie"] = true;
      headers["Set-Cookie"] =
          support_.session_cookie_header(session->token, request);
    }
    if (include_token) {
      payload["token"] = session->token;
    }
    return support_.build_json_response(200, payload, headers);
  } catch (const std::invalid_argument &error) {
    return support_.build_json_response(400,
                                        json{{"status", "bad_request"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  } catch (const std::exception &error) {
    return HttpMessageSupport::BuildFailureResponse(request, error);
  }
}

}  // namespace naim::controller
