#include "naim/api/auth/auth_http_service.h"

#include <algorithm>
#include <cctype>
#include <ranges>
#include <set>
#include <stdexcept>
#include <utility>

#include "naim/api/auth/login_link_http_service.h"
#include "naim/api/auth/user_admin_http_service.h"
#include "naim/control/auth/registration_invites.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"

using nlohmann::json;

namespace {

json ParseJsonBody(const HttpRequest &request) {
  if (request.body.empty()) {
    return json::object();
  }
  return json::parse(request.body);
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

bool StartsWithPathPrefix(const std::string &path, const std::string &prefix) {
  return path.rfind(prefix, 0) == 0;
}

std::string FormatAuthApiUtcTimestamp(const std::string &value) {
  return naim::controller::ControllerTimeSupport::FormatApiUtcTimestamp(value);
}

bool IsSecuredRequestTransportAllowed(const HttpRequest &request,
                                      const AuthHttpSupport &support) {
  return support.IsSecureRequestTransport(request);
}

std::string RequestRemoteAddress(const HttpRequest &request,
                                 const AuthHttpSupport &support) {
  return support.ResolveRequestRemoteAddress(request);
}

std::string
BuildSecuredUserSearchText(const naim::SecuredConnectionUserRecord &user) {
  return user.id + " " + user.name + " " + user.public_key + " " +
         user.fingerprint + " " + user.last_authorized_at + " " +
         user.created_at + " " + user.updated_at;
}

json BuildSecuredConnectionUserPayload(
    const naim::SecuredConnectionUserRecord &user) {
  return json{
      {"id", user.id},
      {"name", user.name},
      {"public_key", user.public_key},
      {"fingerprint", user.fingerprint},
      {"last_authorized_at", user.last_authorized_at.empty()
                                 ? json(nullptr)
                                 : json(user.last_authorized_at)},
      {"created_at", user.created_at},
      {"updated_at", user.updated_at},
      {"revoked_at",
       user.revoked_at.empty() ? json(nullptr) : json(user.revoked_at)},
  };
}

json BuildSecuredConnectionAuthLogPayload(
    const naim::SecuredConnectionAuthLogRecord &log) {
  json payload = json::parse(log.payload_json.empty() ? "{}" : log.payload_json,
                             nullptr, false);
  if (payload.is_discarded()) {
    payload = json::object();
  }
  return json{
      {"id", log.id},
      {"plane_name", log.plane_name},
      {"user_id", log.user_id},
      {"user_name", log.user_name},
      {"fingerprint", log.fingerprint},
      {"event_type", log.event_type},
      {"outcome", log.outcome},
      {"remote_addr", log.remote_addr},
      {"message", log.message},
      {"created_at", log.created_at},
      {"payload", std::move(payload)},
  };
}

bool ContainsString(const std::vector<std::string> &items,
                    const std::string &value) {
  return std::find(items.begin(), items.end(), value) != items.end();
}

constexpr int SshChallengeLifetimeSeconds() { return 5 * 60; }

constexpr int SshSessionLifetimeSeconds() { return 60 * 60; }

json ServiceAccountPayload(const naim::ServiceAccountRecord &account) {
  auto scopes = json::parse(account.scopes_json, nullptr, false);
  if (!scopes.is_array())
    scopes = json::array();
  return json{
      {"id", account.id},
      {"name", account.name},
      {"plane_name", account.plane_name},
      {"scopes", std::move(scopes)},
      {"expires_at", account.expires_at},
      {"created_at", account.created_at},
      {"rotated_at",
       account.rotated_at.empty() ? json(nullptr) : json(account.rotated_at)},
      {"revoked_at",
       account.revoked_at.empty() ? json(nullptr) : json(account.revoked_at)},
      {"last_used_at", account.last_used_at.empty()
                           ? json(nullptr)
                           : json(account.last_used_at)}};
}

std::string NewServiceAccountToken() {
  return naim::controller::NewAccessKeySecret();
}

bool ValidServiceAccountName(std::string_view value) {
  return !value.empty() && value.size() <= 128 &&
         std::ranges::all_of(value, [](unsigned char item) {
           return std::isalnum(item) || item == '.' || item == '_' ||
                  item == ':' || item == '-';
         });
}

std::optional<std::string> BearerToken(const HttpRequest &request) {
  const auto found = request.headers.find("authorization");
  if (found == request.headers.end() || !found->second.starts_with("Bearer "))
    return std::nullopt;
  const auto token = found->second.substr(7);
  return token.empty() ? std::nullopt : std::optional(token);
}

bool ValidFingerprint(std::string_view value) {
  return value.size() == 64 &&
         std::ranges::all_of(value, [](unsigned char item) {
           return std::isdigit(item) || (item >= 'a' && item <= 'f');
         });
}

json NormalizeAccountManifest(const json &value,
                              const AuthHttpSupport &support) {
  if (!value.is_array() || value.empty() || value.size() > 16)
    throw std::invalid_argument("accounts must contain between 1 and 16 entries");
  json normalized = json::array();
  std::set<std::string> names;
  for (const auto &item : value) {
    if (!item.is_object())
      throw std::invalid_argument("account manifest entries must be objects");
    const auto name = support.trim(item.value("name", ""));
    const auto plane_name = support.trim(item.value("plane_name", ""));
    const auto scopes = item.value("scopes", json::array());
    if (!ValidServiceAccountName(name) || !names.insert(name).second ||
        !scopes.is_array() || scopes.empty())
      throw std::invalid_argument("account names must be unique and scopes non-empty");
    std::set<std::string> unique_scopes;
    for (const auto &scope : scopes) {
      if (!scope.is_string() ||
          !naim::controller::ServiceAccountScopes().contains(scope.get<std::string>()))
        throw std::invalid_argument("account manifest contains an unsupported scope");
      unique_scopes.insert(scope.get<std::string>());
    }
    normalized.push_back(
        {{"name", name},
         {"plane_name", plane_name},
         {"scopes", unique_scopes},
         {"expires_at",
          item.value("expires_at", support.sql_timestamp_after_seconds(90 * 24 * 60 * 60))}});
  }
  return normalized;
}

json InstallationGrantPayload(const naim::InstallationGrantRecord &grant) {
  auto accounts = json::parse(grant.account_manifest_json, nullptr, false);
  if (!accounts.is_array())
    accounts = json::array();
  const auto status = !grant.revoked_at.empty()
                          ? "revoked"
                          : !grant.acknowledged_at.empty()
                                ? "acknowledged"
                                : !grant.exchanged_at.empty() ? "exchanged" : "pending";
  return {{"id", grant.id},
          {"plan_fingerprint", grant.plan_fingerprint},
          {"node_key_fingerprint", grant.node_key_fingerprint},
          {"accounts", std::move(accounts)},
          {"status", status},
          {"expires_at", FormatAuthApiUtcTimestamp(grant.expires_at)},
          {"created_at", FormatAuthApiUtcTimestamp(grant.created_at)},
          {"exchanged_at", grant.exchanged_at.empty()
                               ? json(nullptr)
                               : json(FormatAuthApiUtcTimestamp(grant.exchanged_at))},
          {"acknowledged_at", grant.acknowledged_at.empty()
                                  ? json(nullptr)
                                  : json(FormatAuthApiUtcTimestamp(grant.acknowledged_at))},
          {"revoked_at", grant.revoked_at.empty()
                             ? json(nullptr)
                             : json(FormatAuthApiUtcTimestamp(grant.revoked_at))}};
}

json EnvelopePayload(const naim::PublicKeyEncryptedEnvelope &envelope) {
  return {{"algorithm", envelope.algorithm},
          {"wrapped_key", envelope.wrapped_key_base64},
          {"nonce", envelope.nonce_base64},
          {"ciphertext", envelope.ciphertext_base64},
          {"tag", envelope.tag_base64}};
}

void RecordGrantAudit(naim::ControllerStore &store, std::string event_type,
                      std::string outcome, int actor_user_id,
                      std::string grant_id, const HttpRequest &request,
                      json detail = json::object()) {
  store.InsertAuthAuditEvent({0, std::move(event_type), std::move(outcome),
                              actor_user_id, std::move(grant_id),
                              request.remote_address, detail.dump(), ""});
}

} // namespace

AuthHttpService::AuthHttpService(AuthHttpSupport support)
    : support_(std::move(support)) {}

std::optional<HttpResponse>
AuthHttpService::HandleRequest(const std::string &db_path,
                               const HttpRequest &request) const {
  const bool user_storage_route =
      request.path == "/api/v1/user-storage" ||
      StartsWithPathPrefix(request.path, "/api/v1/user-storage/");
  if (!user_storage_route &&
      !StartsWithPathPrefix(request.path, "/api/v1/auth/")) {
    return std::nullopt;
  }
  if (auto restricted =
          LoginLinkHttpService(support_).RestrictLinkSession(db_path, request)) {
    return restricted;
  }
  if (request.path == "/api/v1/user-storage") {
    return HandleUserStorage(db_path, request);
  }
  if (request.path == "/api/v1/user-storage/auth-log") {
    return HandleUserStorageAuthLog(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/user-storage/")) {
    return HandleUserStorageItem(
        db_path, request,
        request.path.substr(std::string("/api/v1/user-storage/").size()));
  }
  if (!StartsWithPathPrefix(request.path, "/api/v1/auth/")) {
    return std::nullopt;
  }
  if (auto response =
          LoginLinkHttpService(support_).HandleRequest(db_path, request)) {
    return response;
  }
  if (request.path == "/api/v1/auth/state") {
    return HandleState(db_path, request);
  }
  if (request.path == "/api/v1/auth/me") {
    return HandleMe(db_path, request);
  }
  if (request.path == "/api/v1/auth/service-account/status") {
    return HandleServiceAccountStatus(db_path, request);
  }
  if (request.path == "/api/v1/auth/logout") {
    return HandleLogout(db_path, request);
  }
  if (request.path == "/api/v1/auth/bootstrap/begin") {
    return HandleBootstrapBegin(db_path, request);
  }
  if (request.path == "/api/v1/auth/bootstrap/finish") {
    return HandleBootstrapFinish(db_path, request);
  }
  if (request.path == "/api/v1/auth/login/begin") {
    return HandleLoginBegin(db_path, request);
  }
  if (request.path == "/api/v1/auth/login/finish") {
    return HandleLoginFinish(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/auth/invite/")) {
    return HandleInviteLookup(db_path, request);
  }
  if (request.path == "/api/v1/auth/register/begin") {
    return HandleRegisterBegin(db_path, request);
  }
  if (request.path == "/api/v1/auth/register/finish") {
    return HandleRegisterFinish(db_path, request);
  }
  if (request.path == "/api/v1/auth/invites") {
    return HandleInvites(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/auth/invites/")) {
    return HandleInviteDelete(db_path, request);
  }
  if (request.path == "/api/v1/auth/ssh-keys") {
    return HandleSshKeys(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/auth/ssh-keys/")) {
    return HandleSshKeyDelete(db_path, request);
  }
  if (request.path == "/api/v1/auth/ssh/challenge") {
    return HandleSshChallenge(db_path, request);
  }
  if (request.path == "/api/v1/auth/ssh/verify") {
    return HandleSshVerify(db_path, request);
  }
  if (request.path == "/api/v1/auth/service-accounts") {
    return HandleServiceAccounts(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/auth/service-accounts/")) {
    return HandleServiceAccountItem(
        db_path, request,
        request.path.substr(
            std::string("/api/v1/auth/service-accounts/").size()));
  }
  if (request.path == "/api/v1/auth/installation-grants/exchange") {
    return HandleInstallationGrantExchange(db_path, request);
  }
  if (request.path == "/api/v1/auth/installation-grants/audit") {
    return HandleInstallationGrantAudit(db_path, request);
  }
  if (request.path == "/api/v1/auth/installation-grants") {
    return HandleInstallationGrants(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/auth/installation-grants/")) {
    return HandleInstallationGrantItem(
        db_path, request,
        request.path.substr(
            std::string("/api/v1/auth/installation-grants/").size()));
  }
  if (auto response =
          UserAdminHttpService(support_).HandleRequest(db_path, request)) {
    return response;
  }
  return support_.build_json_response(404, json{{"status", "not_found"}}, {});
}

HttpResponse AuthHttpService::HandleInstallationGrants(
    const std::string &db_path, const HttpRequest &request) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto admin = support_.require_controller_admin_user(store, request);
    if (!admin.has_value())
      return support_.build_json_response(403, json{{"status", "forbidden"}}, {});
    if (request.method == "GET") {
      auto items = json::array();
      for (const auto &grant : store.LoadInstallationGrants(true))
        items.push_back(InstallationGrantPayload(grant));
      return support_.build_json_response(200, {{"items", std::move(items)}}, {});
    }
    if (request.method != "POST")
      return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
    const auto body = ParseJsonBody(request);
    const auto plan_fingerprint = support_.trim(body.value("plan_fingerprint", ""));
    const auto node_public_key_pem = body.value("node_public_key_pem", "");
    const auto expires_in_seconds = body.value("expires_in_seconds", 3600);
    if (!ValidFingerprint(plan_fingerprint) || node_public_key_pem.size() > 16384 ||
        expires_in_seconds < 300 || expires_in_seconds > 3600)
      return support_.build_json_response(
          400, {{"status", "invalid_installation_grant"}}, {});
    const auto accounts = NormalizeAccountManifest(body.value("accounts", json::array()), support_);
    // Parse and exercise the public key before persisting an unusable grant.
    (void)naim::EncryptForRsaPublicKeyPem("{}", node_public_key_pem,
                                         "naim-installation-grant-validation");
    const auto token = "naim_ig_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
    naim::InstallationGrantRecord grant;
    grant.id = "ig-" + naim::ComputeSha256Hex(token).substr(0, 24);
    grant.token_hash = naim::ComputeSha256Hex(token);
    grant.plan_fingerprint = plan_fingerprint;
    grant.node_public_key_pem = node_public_key_pem;
    grant.node_key_fingerprint = naim::ComputeSha256Hex(node_public_key_pem);
    grant.account_manifest_json = accounts.dump();
    grant.expires_at = support_.sql_timestamp_after_seconds(expires_in_seconds);
    grant.created_by_user_id = admin->id;
    store.InsertInstallationGrant(grant);
    RecordGrantAudit(store, "installation_grant.create", "success", admin->id,
                     grant.id, request,
                     {{"plan_fingerprint", plan_fingerprint},
                      {"node_key_fingerprint", grant.node_key_fingerprint}});
    auto payload = InstallationGrantPayload(*store.LoadInstallationGrantById(grant.id));
    payload["token"] = token;
    payload["token_visible_once"] = true;
    return support_.build_json_response(201, payload, {{"Cache-Control", "no-store"}});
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
    const auto token = BearerToken(request);
    if (!token.has_value()) {
      RecordGrantAudit(store, "installation_grant.exchange", "failure", 0,
                       "", request, {{"reason", "missing_bearer_token"}});
      return support_.build_json_response(403, {{"status", "forbidden"}}, {});
    }
    auto grant = store.LoadActiveInstallationGrantByTokenHash(
        naim::ComputeSha256Hex(*token));
    if (!grant.has_value()) {
      RecordGrantAudit(store, "installation_grant.exchange", "failure", 0,
                       "", request,
                       {{"reason", "invalid_or_expired_grant"}});
      return support_.build_json_response(403, {{"status", "invalid_or_expired_grant"}}, {});
    }
    const auto body = ParseJsonBody(request);
    const auto plan_fingerprint = support_.trim(body.value("plan_fingerprint", ""));
    const auto exchange_id = support_.trim(body.value("exchange_id", ""));
    if (plan_fingerprint != grant->plan_fingerprint || exchange_id.empty() ||
        exchange_id.size() > 128) {
      RecordGrantAudit(store, "installation_grant.exchange", "failure", 0,
                       grant->id, request,
                       {{"reason", "grant_binding_mismatch"},
                        {"exchange_id", exchange_id}});
      return support_.build_json_response(409, {{"status", "grant_binding_mismatch"}}, {});
    }
    if (!grant->exchange_id.empty()) {
      if (grant->exchange_id != exchange_id) {
        RecordGrantAudit(store, "installation_grant.exchange", "failure", 0,
                         grant->id, request,
                         {{"reason", "grant_already_exchanged"},
                          {"exchange_id", exchange_id}});
        return support_.build_json_response(409, {{"status", "grant_already_exchanged"}}, {});
      }
      return support_.build_json_response(
          200, json::parse(grant->response_envelope_json),
          {{"Cache-Control", "no-store"}});
    }
    const auto manifest = json::parse(grant->account_manifest_json);
    const auto now = support_.utc_now_sql_timestamp();
    const auto receipt = "naim_igr_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
    std::vector<naim::ServiceAccountRecord> accounts;
    auto account_payloads = json::array();
    for (const auto &entry : manifest) {
      const auto name = entry.at("name").get<std::string>();
      const auto service_token = naim::controller::NewAccessKeySecret();
      const auto existing = store.LoadServiceAccountByName(name);
      naim::ServiceAccountRecord account;
      account.id = existing.has_value()
                       ? existing->id
                       : "sa-" + naim::ComputeSha256Hex(name + now + service_token).substr(0, 24);
      account.name = name;
      account.token_hash = naim::ComputeSha256Hex(service_token);
      account.owner_user_id = grant->created_by_user_id;
      account.plane_name = entry.value("plane_name", "");
      account.scopes_json = entry.at("scopes").dump();
      account.expires_at = entry.at("expires_at").get<std::string>();
      accounts.push_back(account);
      account_payloads.push_back({{"id", account.id},
                                  {"name", account.name},
                                  {"plane_name", account.plane_name},
                                  {"scopes", entry.at("scopes")},
                                  {"expires_at", account.expires_at},
                                  {"token", service_token}});
    }
    const auto aad = grant->id + "\n" + grant->plan_fingerprint + "\n" + exchange_id;
    const auto plaintext = json{{"schema", "naim.installation-credentials.v1"},
                                {"grant_id", grant->id},
                                {"plan_fingerprint", grant->plan_fingerprint},
                                {"exchange_id", exchange_id},
                                {"receipt", receipt},
                                {"accounts", std::move(account_payloads)}}
                               .dump();
    const auto encrypted = naim::EncryptForRsaPublicKeyPem(
        plaintext, grant->node_public_key_pem, aad);
    const auto response = json{{"schema", "naim.installation-grant.exchange.v1"},
                               {"grant_id", grant->id},
                               {"exchange_id", exchange_id},
                               {"aad", aad},
                               {"envelope", EnvelopePayload(encrypted)}};
    if (!store.CompleteInstallationGrantExchange(
            grant->id, exchange_id, response.dump(),
            naim::ComputeSha256Hex(receipt), now, accounts)) {
      const auto current = store.LoadActiveInstallationGrantByTokenHash(
          naim::ComputeSha256Hex(*token));
      if (current.has_value() && current->exchange_id == exchange_id)
        return support_.build_json_response(
            200, json::parse(current->response_envelope_json),
            {{"Cache-Control", "no-store"}});
      return support_.build_json_response(409, {{"status", "grant_exchange_conflict"}}, {});
    }
    RecordGrantAudit(store, "installation_grant.exchange", "success", 0,
                     grant->id, request, {{"exchange_id", exchange_id}});
    return support_.build_json_response(200, response, {{"Cache-Control", "no-store"}});
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400, {{"status", "installation_grant_exchange_failed"}, {"message", error.what()}}, {});
  }
}

HttpResponse AuthHttpService::HandleInstallationGrantItem(
    const std::string &db_path, const HttpRequest &request,
    const std::string &grant_path) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto slash = grant_path.find('/');
    const auto id = grant_path.substr(0, slash);
    const auto action = slash == std::string::npos ? "" : grant_path.substr(slash + 1);
    if (id.empty())
      return support_.build_json_response(404, {{"status", "not_found"}}, {});
    if (request.method == "POST" && action == "ack") {
      const auto token = BearerToken(request);
      const auto grant = token.has_value()
                             ? store.LoadActiveInstallationGrantByTokenHash(
                                   naim::ComputeSha256Hex(*token))
                             : std::nullopt;
      const auto receipt = ParseJsonBody(request).value("receipt", "");
      const auto receipt_hash = naim::ComputeSha256Hex(receipt);
      if (!grant.has_value() || grant->id != id || receipt.empty() ||
          grant->receipt_hash != receipt_hash) {
        RecordGrantAudit(store, "installation_grant.ack", "failure", 0, id,
                         request, {{"reason", "invalid_grant_or_receipt"}});
        return support_.build_json_response(403, {{"status", "grant_ack_failed"}}, {});
      }
      const auto now = support_.utc_now_sql_timestamp();
      for (const auto &account_manifest :
           json::parse(grant->account_manifest_json)) {
        const auto scopes = account_manifest.value("scopes", json::array());
        if (std::find(scopes.begin(), scopes.end(), "installation:reconcile") ==
            scopes.end())
          continue;
        const auto account = store.LoadServiceAccountByName(
            account_manifest.value("name", ""));
        if (account.has_value() && account->revoked_at.empty())
          (void)store.RevokeServiceAccount(account->id, now);
      }
      if (!store.AcknowledgeInstallationGrant(id, receipt_hash, now)) {
        RecordGrantAudit(store, "installation_grant.ack", "failure", 0, id,
                         request, {{"reason", "concurrent_grant_transition"}});
        return support_.build_json_response(409, {{"status", "grant_ack_conflict"}}, {});
      }
      RecordGrantAudit(store, "installation_grant.ack", "success", 0, id,
                       request);
      return support_.build_json_response(200, {{"id", id}, {"status", "acknowledged"}}, {});
    }
    const auto admin = support_.require_controller_admin_user(store, request);
    if (!admin.has_value())
      return support_.build_json_response(403, {{"status", "forbidden"}}, {});
    if (request.method != "DELETE" || !action.empty())
      return support_.build_json_response(405, {{"status", "method_not_allowed"}}, {});
    if (!store.RevokeInstallationGrant(id, support_.utc_now_sql_timestamp())) {
      RecordGrantAudit(store, "installation_grant.revoke", "failure",
                       admin->id, id, request,
                       {{"reason", "grant_terminal"}});
      return support_.build_json_response(409, {{"status", "grant_terminal"}}, {});
    }
    RecordGrantAudit(store, "installation_grant.revoke", "success", admin->id,
                     id, request);
    return support_.build_json_response(200, {{"id", id}, {"status", "revoked"}}, {});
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
    auto items = json::array();
    for (const auto &event : store.LoadAuthAuditEvents(std::nullopt, 200)) {
      items.push_back({{"id", event.id},
                       {"event_type", event.event_type},
                       {"outcome", event.outcome},
                       {"actor_user_id", event.actor_user_id > 0
                                             ? json(event.actor_user_id)
                                             : json(nullptr)},
                       {"grant_id", event.grant_id},
                       {"remote_addr", event.remote_addr},
                       {"detail", json::parse(event.detail_json)},
                       {"created_at", FormatAuthApiUtcTimestamp(event.created_at)}});
    }
    return support_.build_json_response(200, {{"items", std::move(items)}}, {});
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
    const auto admin = support_.require_controller_admin_user(store, request);
    const auto service = admin.has_value()
                             ? std::optional<std::pair<naim::UserRecord,
                                                       naim::AuthSessionRecord>>{}
                             : support_.authenticate_controller_service_account(
                                   store, request, "service-accounts:write");
    if (!admin.has_value() && !service.has_value())
      return support_.build_json_response(403, json{{"status", "forbidden"}},
                                          {});
    if (request.method == "GET") {
      auto items = json::array();
      for (const auto &account : store.LoadServiceAccounts(false))
        items.push_back(ServiceAccountPayload(account));
      return support_.build_json_response(
          200, json{{"items", std::move(items)}}, {});
    }
    if (request.method != "POST")
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    const auto body = ParseJsonBody(request);
    const auto name = support_.trim(body.value("name", ""));
    const auto plane_name = support_.trim(body.value("plane_name", ""));
    const auto scopes = body.value("scopes", json::array());
    if (!ValidServiceAccountName(name) || !scopes.is_array() || scopes.empty())
      return support_.build_json_response(
          400,
          json{{"status", "invalid_service_account"},
               {"message", "name and at least one scope are required"}},
          {});
    for (const auto &scope : scopes)
      if (!scope.is_string() ||
          !naim::controller::ServiceAccountScopes().contains(scope.get<std::string>()))
        return support_.build_json_response(
            400, json{{"status", "invalid_service_account_scope"}}, {});
    const auto token = NewServiceAccountToken();
    const auto now = support_.utc_now_sql_timestamp();
    naim::ServiceAccountRecord account;
    account.id =
        "sa-" + naim::ComputeSha256Hex(name + now + token).substr(0, 24);
    account.name = name;
    account.token_hash = naim::ComputeSha256Hex(token);
    account.owner_user_id = admin.has_value() ? admin->id : service->first.id;
    account.plane_name = plane_name;
    account.scopes_json = scopes.dump();
    account.expires_at = body.value(
        "expires_at", support_.sql_timestamp_after_seconds(365 * 24 * 60 * 60));
    account.last_used_at = "";
    const auto ensure = body.value("ensure", false);
    if (ensure)
      store.UpsertServiceAccount(account);
    else
      store.InsertServiceAccount(account);
    const auto stored = ensure ? store.LoadServiceAccountByName(account.name)
                               : store.LoadServiceAccountById(account.id);
    if (!stored.has_value())
      throw std::runtime_error("service account was not persisted");
    auto payload = ServiceAccountPayload(*stored);
    payload["token"] = token;
    payload["token_visible_once"] = true;
    payload["ensured"] = ensure;
    return support_.build_json_response(ensure ? 200 : 201, payload,
                                        {{"Cache-Control", "no-store"}});
  } catch (const std::exception &error) {
    return support_.build_json_response(
        400,
        json{{"status", "service_account_failed"}, {"message", error.what()}},
        {});
  }
}

HttpResponse AuthHttpService::HandleServiceAccountItem(
    const std::string &db_path, const HttpRequest &request,
    const std::string &account_path) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!support_.require_controller_admin_user(store, request).has_value())
      return support_.build_json_response(403, json{{"status", "forbidden"}},
                                          {});
    const auto slash = account_path.find('/');
    const auto id = account_path.substr(0, slash);
    const auto action =
        slash == std::string::npos ? "" : account_path.substr(slash + 1);
    if (id.empty() || !store.LoadServiceAccountById(id).has_value())
      return support_.build_json_response(404, json{{"status", "not_found"}},
                                          {});
    const auto now = support_.utc_now_sql_timestamp();
    if (request.method == "POST" && action == "rotate") {
      const auto token = NewServiceAccountToken();
      if (!store.RotateServiceAccount(id, naim::ComputeSha256Hex(token), now))
        return support_.build_json_response(
            409, json{{"status", "service_account_revoked"}}, {});
      auto payload = ServiceAccountPayload(*store.LoadServiceAccountById(id));
      payload["token"] = token;
      payload["token_visible_once"] = true;
      return support_.build_json_response(200, payload,
                                          {{"Cache-Control", "no-store"}});
    }
    if (request.method == "DELETE" && action.empty()) {
      if (!store.RevokeServiceAccount(id, now))
        return support_.build_json_response(
            409, json{{"status", "service_account_revoked"}}, {});
      return support_.build_json_response(
          200, ServiceAccountPayload(*store.LoadServiceAccountById(id)), {});
    }
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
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
            {"setup_required", store.LoadUserCount() == 0},
            {"authenticated", session.has_value()},
            {"user", session.has_value()
                         ? support_.build_user_payload(session->first)
                         : json(nullptr)},
            {"login_link", session.has_value()
                               ? LoginLinkHttpService::SessionPayload(
                                     session->first, session->second)
                               : json(nullptr)},
            {"rp_id", support_.resolve_webauthn_rp_id(request)},
            {"origin", support_.resolve_webauthn_origin(request)},
        },
        {});
  } catch (const std::exception &error) {
    return support_.build_json_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}}, {});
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
    return support_.build_json_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}}, {});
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
    return support_.build_json_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}}, {});
  }
  return support_.build_json_response(
      200, json{{"status", "logged_out"}},
      {{"Set-Cookie", support_.clear_session_cookie_header(request)}});
}

HttpResponse
AuthHttpService::HandleBootstrapBegin(const std::string &db_path,
                                      const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = ParseJsonBody(request);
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
    if (store.LoadUserCount() != 0) {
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
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse
AuthHttpService::HandleBootstrapFinish(const std::string &db_path,
                                       const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = ParseJsonBody(request);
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
    const auto user = store.CreateBootstrapAdmin(flow->username);
    const json credential = verification.at("registrationInfo");
    store.InsertWebAuthnCredential(naim::WebAuthnCredentialRecord{
        0,
        user.id,
        credential.value("credentialID", std::string{}),
        credential.value("credentialPublicKey", std::string{}),
        static_cast<std::uint32_t>(credential.value("counter", 0)),
        json(credential.value("transports", json::array())).dump(),
        "",
        "",
        "",
    });
    const std::string session_token =
        support_.create_controller_session(store, user.id, "web", "");
    support_.erase_pending_webauthn_flow(flow_id);
    return support_.build_json_response(
        200, json{{"user", support_.build_user_payload(user)}},
        {{"Set-Cookie",
          support_.session_cookie_header(session_token, request)}});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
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
    const json body = ParseJsonBody(request);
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
    return support_.build_json_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}}, {});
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
    const json body = ParseJsonBody(request);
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
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
  }
}

HttpResponse
AuthHttpService::HandleInviteLookup(const std::string &db_path,
                                    const HttpRequest &request) const {
  if (request.method != "GET") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const std::string token =
        request.path.substr(std::string("/api/v1/auth/invite/").size());
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto invite =
        store.LoadRegistrationInviteByTokenHash(naim::ComputeSha256Hex(token));
    const bool valid = invite.has_value() && invite->revoked_at.empty() &&
                       invite->used_at.empty() &&
                       invite->expires_at >= support_.utc_now_sql_timestamp();
    json payload = valid ? support_.build_invite_payload(*invite) : json(nullptr);
    if (valid && invite->target_user_id > 0) {
      const auto target = store.LoadUserById(invite->target_user_id);
      payload["username"] = target.has_value() ? json(target->username)
                                               : json(nullptr);
    }
    return support_.build_json_response(
        valid ? 200 : 404, json{{"valid", valid}, {"invite", payload}}, {});
  } catch (const std::exception &error) {
    return support_.build_json_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}}, {});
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
    const json body = ParseJsonBody(request);
    const std::string invite_token = body.value("invite_token", std::string{});
    std::string username = support_.trim(body.value("username", std::string{}));
    if (invite_token.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"}, {"message", "invite_token is required"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const std::string invite_token_hash = naim::ComputeSha256Hex(invite_token);
    const auto invite = store.LoadRegistrationInviteByTokenHash(invite_token_hash);
    if (!invite.has_value() || !invite->revoked_at.empty() ||
        !invite->used_at.empty() ||
        invite->expires_at < support_.utc_now_sql_timestamp()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message",
                "invite is missing, expired, revoked, or already used"}},
          {});
    }
    // A recovery invite adds a passkey to its target user. The username in
    // the request is not used.
    int recovered_user_id = 0;
    if (invite->target_user_id > 0) {
      const auto target = store.LoadUserById(invite->target_user_id);
      if (!target.has_value() || target->disabled) {
        return support_.build_json_response(
            409,
            json{{"status", "conflict"},
                 {"message", "the recovery invite user is not available"}},
            {});
      }
      username = target->username;
      recovered_user_id = target->id;
    } else if (username.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"}, {"message", "username is required"}},
          {});
    } else if (store.LoadUserByUsername(username).has_value()) {
      return support_.build_json_response(
          409,
          json{{"status", "conflict"},
               {"message", "username is already taken"}},
          {});
    }
    const std::string flow_id = naim::RandomTokenBase64(24);
    const std::string challenge = naim::RandomTokenBase64(32);
    const PendingWebAuthnFlow flow{
        flow_id,
        recovered_user_id > 0 ? "recover" : "register",
        username,
        invite_token_hash,
        recovered_user_id,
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
    return support_.build_json_response(
        500, json{{"status", "internal_error"}, {"message", error.what()}}, {});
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
    const json body = ParseJsonBody(request);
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
    std::optional<naim::UserRecord> recovered;
    if (flow->flow_kind == "recover") {
      recovered = store.LoadUserById(flow->user_id);
      if (!recovered.has_value() || recovered->disabled ||
          !store.MarkRegistrationInviteUsed(flow->invite_token_hash,
                                            recovered->id,
                                            support_.utc_now_sql_timestamp())) {
        return support_.build_json_response(
            410,
            json{{"status", "expired"},
                 {"message", "the recovery invite is no longer valid"}},
            {});
      }
    }
    const auto user = recovered.has_value()
                          ? *recovered
                          : store.CreateInvitedUser(flow->invite_token_hash,
                                                    flow->username);
    const json credential = verification.at("registrationInfo");
    store.InsertWebAuthnCredential(naim::WebAuthnCredentialRecord{
        0,
        user.id,
        credential.value("credentialID", std::string{}),
        credential.value("credentialPublicKey", std::string{}),
        static_cast<std::uint32_t>(credential.value("counter", 0)),
        json(credential.value("transports", json::array())).dump(),
        "",
        "",
        "",
    });
    const std::string session_token =
        support_.create_controller_session(store, user.id, "web", "");
    support_.erase_pending_webauthn_flow(flow_id);
    return support_.build_json_response(
        200, json{{"user", support_.build_user_payload(user)}},
        {{"Set-Cookie",
          support_.session_cookie_header(session_token, request)}});
  } catch (const std::exception &error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.path}},
                                        {});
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
      json items = json::array();
      for (const auto &invite : store.LoadActiveRegistrationInvites()) {
        items.push_back(support_.build_invite_payload(invite));
      }
      return support_.build_json_response(200, json{{"items", items}}, {});
    }
    if (request.method == "POST") {
      const std::string token = naim::controller::NewRegistrationInviteToken();
      const auto invite = store.CreateRegistrationInvite(
          admin->id, naim::ComputeSha256Hex(token),
          support_.sql_timestamp_after_seconds(
              naim::controller::kRegistrationInviteLifetimeSeconds));
      json item = support_.build_invite_payload(invite);
      item["token"] = token;
      item["registration_url"] = support_.build_registration_url(request, token);
      return support_.build_json_response(
          200, json{{"invite", item}, {"token_visible_once", true}},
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
                                    const HttpRequest &request) const {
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
    const int invite_id = std::stoi(
        request.path.substr(std::string("/api/v1/auth/invites/").size()));
    const bool revoked = store.RevokeRegistrationInvite(
        invite_id, support_.utc_now_sql_timestamp());
    return support_.build_json_response(revoked ? 200 : 404,
                                        json{{"revoked", revoked}}, {});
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
      json items = json::array();
      for (const auto &key : store.LoadActiveUserSshKeys(session->first.id)) {
        items.push_back(support_.build_ssh_key_payload(key));
      }
      return support_.build_json_response(200, json{{"items", items}}, {});
    }
    if (request.method == "POST") {
      const json body = ParseJsonBody(request);
      const std::string public_key =
          support_.trim(body.value("public_key", std::string{}));
      if (public_key.empty()) {
        return support_.build_json_response(
            400,
            json{{"status", "bad_request"},
                 {"message", "public_key is required"}},
            {});
      }
      const naim::UserSshKeyRecord ssh_key{
          0,
          session->first.id,
          support_.trim(body.value("label", std::string{})),
          public_key,
          support_.compute_ssh_public_key_fingerprint(public_key),
          "",
          "",
          "",
      };
      store.InsertUserSshKey(ssh_key);
      const auto created = store.LoadActiveUserSshKeyByFingerprint(
          session->first.id, ssh_key.fingerprint);
      return support_.build_json_response(
          200,
          json{{"ssh_key", created.has_value()
                               ? support_.build_ssh_key_payload(*created)
                               : support_.build_ssh_key_payload(ssh_key)}},
          {});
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
AuthHttpService::HandleSshKeyDelete(const std::string &db_path,
                                    const HttpRequest &request) const {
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
    const int ssh_key_id = std::stoi(
        request.path.substr(std::string("/api/v1/auth/ssh-keys/").size()));
    const auto ssh_key = store.LoadActiveUserSshKeyById(ssh_key_id);
    if (!ssh_key.has_value() || ssh_key->user_id != session->first.id) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "SSH key not found"}},
          {});
    }
    const bool revoked =
        store.RevokeUserSshKey(ssh_key_id, support_.utc_now_sql_timestamp());
    return support_.build_json_response(revoked ? 200 : 404,
                                        json{{"revoked", revoked}}, {});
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
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "admin authentication required"}},
          {});
    }
    if (request.method == "GET") {
      std::optional<std::string> search;
      if (const auto it = request.query_params.find("search");
          it != request.query_params.end() && !it->second.empty()) {
        search = it->second;
      }
      const bool include_revoked =
          request.query_params.find("include_revoked") !=
              request.query_params.end() &&
          request.query_params.at("include_revoked") == "true";
      json items = json::array();
      for (const auto &user :
           store.LoadSecuredConnectionUsers(search, include_revoked)) {
        items.push_back(BuildSecuredConnectionUserPayload(user));
      }
      return support_.build_json_response(
          200, json{{"items", std::move(items)}}, {});
    }
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const json body = ParseJsonBody(request);
    naim::SecuredConnectionUserRecord user;
    user.id =
        "scu_" + support_.sanitize_token_for_path(naim::RandomTokenBase64(18));
    user.name = support_.trim(body.value("name", std::string{}));
    user.public_key = support_.trim(body.value("public_key", std::string{}));
    if (user.name.empty() || user.public_key.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "name and public_key are required"}},
          {});
    }
    user.fingerprint =
        support_.compute_ssh_public_key_fingerprint(user.public_key);
    user.search_text = BuildSecuredUserSearchText(user);
    store.UpsertSecuredConnectionUser(user);
    const auto saved = store.LoadActiveSecuredConnectionUser(user.id);
    return support_.build_json_response(
        201,
        json{{"item", BuildSecuredConnectionUserPayload(saved.value_or(user))}},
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

HttpResponse
AuthHttpService::HandleUserStorageItem(const std::string &db_path,
                                       const HttpRequest &request,
                                       const std::string &user_id) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (!support_.require_controller_admin_user(store, request).has_value()) {
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "admin authentication required"}},
          {});
    }
    const auto current = store.LoadActiveSecuredConnectionUser(user_id);
    if (!current.has_value()) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "user not found"}},
          {});
    }
    if (request.method == "DELETE") {
      store.RevokeSecuredConnectionUser(user_id,
                                        support_.utc_now_sql_timestamp());
      return support_.build_json_response(200, json{{"status", "revoked"}}, {});
    }
    if (request.method != "PATCH") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const json body = ParseJsonBody(request);
    naim::SecuredConnectionUserRecord next = *current;
    if (body.contains("name")) {
      next.name = support_.trim(body.value("name", std::string{}));
    }
    if (body.contains("public_key")) {
      next.public_key = support_.trim(body.value("public_key", std::string{}));
      next.fingerprint =
          support_.compute_ssh_public_key_fingerprint(next.public_key);
    }
    if (next.name.empty() || next.public_key.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "name and public_key are required"}},
          {});
    }
    next.search_text = BuildSecuredUserSearchText(next);
    store.UpsertSecuredConnectionUser(next);
    const auto saved = store.LoadActiveSecuredConnectionUser(user_id);
    return support_.build_json_response(
        200,
        json{{"item", BuildSecuredConnectionUserPayload(saved.value_or(next))}},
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
      return support_.build_json_response(
          401,
          json{{"status", "unauthorized"},
               {"message", "admin authentication required"}},
          {});
    }
    std::optional<std::string> plane_name;
    if (const auto it = request.query_params.find("plane_name");
        it != request.query_params.end() && !it->second.empty()) {
      plane_name = it->second;
    }
    std::optional<std::string> user_id;
    if (const auto it = request.query_params.find("user_id");
        it != request.query_params.end() && !it->second.empty()) {
      user_id = it->second;
    }
    int limit = 100;
    if (const auto it = request.query_params.find("limit");
        it != request.query_params.end() && !it->second.empty()) {
      limit = std::stoi(it->second);
    }
    json items = json::array();
    for (const auto &log :
         store.LoadSecuredConnectionAuthLog(plane_name, user_id, limit)) {
      items.push_back(BuildSecuredConnectionAuthLogPayload(log));
    }
    return support_.build_json_response(200, json{{"items", std::move(items)}},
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
AuthHttpService::HandleSshChallenge(const std::string &db_path,
                                    const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = ParseJsonBody(request);
    const std::string username = support_.trim(
        body.value("username", body.value("name", std::string{})));
    const std::string plane_name =
        support_.trim(body.value("plane_name", std::string{}));
    const std::string fingerprint =
        support_.trim(body.value("fingerprint", std::string{}));
    if (plane_name.empty() || fingerprint.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "plane_name and fingerprint are required"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "plane not found"}},
          {});
    }
    const bool secured_enabled =
        desired_state->secured_connection.has_value() &&
        desired_state->secured_connection->enabled;
    if (secured_enabled) {
      if (!IsSecuredRequestTransportAllowed(request, support_)) {
        store.InsertSecuredConnectionAuthLog({
            0,
            plane_name,
            "",
            username,
            fingerprint,
            "challenge",
            "rejected",
            RequestRemoteAddress(request, support_),
            "HTTPS/TLS is required for secured connection authentication",
            "",
            "{}",
        });
        return support_.build_json_response(
            403,
            json{{"status", "forbidden"},
                 {"message",
                  "secured connection authentication requires HTTPS/TLS"}},
            {});
      }
      const auto secured_user =
          store.LoadActiveSecuredConnectionUserByFingerprint(fingerprint);
      if (!secured_user.has_value()) {
        store.InsertSecuredConnectionAuthLog({
            0,
            plane_name,
            "",
            username,
            fingerprint,
            "challenge",
            "rejected",
            RequestRemoteAddress(request, support_),
            "secured connection user or fingerprint not found",
            "",
            "{}",
        });
        return support_.build_json_response(
            404,
            json{{"status", "not_found"},
                 {"message",
                  "secured connection user or fingerprint not found"}},
            {});
      }
      if (!ContainsString(desired_state->secured_connection->user_ids,
                          secured_user->id)) {
        store.InsertSecuredConnectionAuthLog({
            0,
            plane_name,
            secured_user->id,
            secured_user->name,
            fingerprint,
            "challenge",
            "rejected",
            RequestRemoteAddress(request, support_),
            "user is not allowed for secured plane",
            "",
            "{}",
        });
        return support_.build_json_response(
            403,
            json{{"status", "forbidden"},
                 {"message", "user is not allowed for secured plane"}},
            {});
      }
      PendingSshChallenge challenge;
      challenge.challenge_id = naim::RandomTokenBase64(24);
      challenge.secured_connection = true;
      challenge.secured_user_id = secured_user->id;
      challenge.username = secured_user->name;
      challenge.plane_name = plane_name;
      challenge.fingerprint = fingerprint;
      challenge.challenge_token = naim::RandomTokenBase64(24);
      challenge.expires_at =
          support_.sql_timestamp_after_seconds(SshChallengeLifetimeSeconds());
      challenge.message = support_.build_ssh_challenge_message(
          challenge.username, challenge.plane_name, challenge.challenge_token,
          challenge.expires_at);
      support_.save_pending_ssh_challenge(challenge);
      store.InsertSecuredConnectionAuthLog({
          0,
          plane_name,
          secured_user->id,
          secured_user->name,
          fingerprint,
          "challenge",
          "accepted",
          RequestRemoteAddress(request, support_),
          "",
          "",
          "{}",
      });
      return support_.build_json_response(
          200,
          json{{"challenge_id", challenge.challenge_id},
               {"challenge_token", challenge.challenge_token},
               {"expires_at", FormatAuthApiUtcTimestamp(challenge.expires_at)},
               {"message", challenge.message}},
          {});
    }
    const auto user = store.LoadUserByUsername(username);
    if (!user.has_value() || user->disabled) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "user not found"}},
          {});
    }
    const auto ssh_key =
        store.LoadActiveUserSshKeyByFingerprint(user->id, fingerprint);
    if (!ssh_key.has_value()) {
      return support_.build_json_response(
          404,
          json{{"status", "not_found"},
               {"message", "SSH key fingerprint not found for user"}},
          {});
    }
    PendingSshChallenge challenge;
    challenge.challenge_id = naim::RandomTokenBase64(24);
    challenge.user_id = user->id;
    challenge.ssh_key_id = ssh_key->id;
    challenge.username = user->username;
    challenge.plane_name = plane_name;
    challenge.fingerprint = fingerprint;
    challenge.challenge_token = naim::RandomTokenBase64(24);
    challenge.expires_at =
        support_.sql_timestamp_after_seconds(SshChallengeLifetimeSeconds());
    challenge.message = support_.build_ssh_challenge_message(
        challenge.username, challenge.plane_name, challenge.challenge_token,
        challenge.expires_at);
    support_.save_pending_ssh_challenge(challenge);
    return support_.build_json_response(
        200,
        json{{"challenge_id", challenge.challenge_id},
             {"challenge_token", challenge.challenge_token},
             {"expires_at", FormatAuthApiUtcTimestamp(challenge.expires_at)},
             {"message", challenge.message}},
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
AuthHttpService::HandleSshVerify(const std::string &db_path,
                                 const HttpRequest &request) const {
  if (request.method != "POST") {
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = ParseJsonBody(request);
    const std::string challenge_id = body.value("challenge_id", std::string{});
    const std::string signature = body.value("signature", std::string{});
    const bool issue_cookie =
        ParseOptionalBooleanField(body, "issue_cookie", false);
    const bool include_token =
        ParseOptionalBooleanField(body, "include_token", !issue_cookie);
    if (challenge_id.empty() || signature.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "challenge_id and signature are required"}},
          {});
    }
    const auto challenge = support_.load_pending_ssh_challenge(challenge_id);
    if (!challenge.has_value() ||
        challenge->expires_at < support_.utc_now_sql_timestamp()) {
      return support_.build_json_response(
          410,
          json{{"status", "expired"},
               {"message", "SSH challenge is missing or expired"}},
          {});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (challenge->secured_connection) {
      if (!IsSecuredRequestTransportAllowed(request, support_)) {
        store.InsertSecuredConnectionAuthLog({
            0,
            challenge->plane_name,
            challenge->secured_user_id,
            challenge->username,
            challenge->fingerprint,
            "verify",
            "rejected",
            RequestRemoteAddress(request, support_),
            "HTTPS/TLS is required for secured connection authentication",
            "",
            "{}",
        });
        return support_.build_json_response(
            403,
            json{{"status", "forbidden"},
                 {"message",
                  "secured connection authentication requires HTTPS/TLS"}},
            {});
      }
      const auto secured_user =
          store.LoadActiveSecuredConnectionUser(challenge->secured_user_id);
      if (!secured_user.has_value()) {
        store.InsertSecuredConnectionAuthLog({
            0,
            challenge->plane_name,
            challenge->secured_user_id,
            challenge->username,
            challenge->fingerprint,
            "verify",
            "rejected",
            RequestRemoteAddress(request, support_),
            "secured connection user not found",
            "",
            "{}",
        });
        return support_.build_json_response(
            404,
            json{{"status", "not_found"},
                 {"message", "secured connection user not found"}},
            {});
      }
      if (!support_.verify_ssh_detached_signature(
              challenge->username, secured_user->public_key, challenge->message,
              signature)) {
        store.InsertSecuredConnectionAuthLog({
            0,
            challenge->plane_name,
            secured_user->id,
            secured_user->name,
            challenge->fingerprint,
            "verify",
            "rejected",
            RequestRemoteAddress(request, support_),
            "SSH signature verification failed",
            "",
            "{}",
        });
        return support_.build_json_response(
            403,
            json{{"status", "forbidden"},
                 {"message", "SSH signature verification failed"}},
            {});
      }
      const std::string now = support_.utc_now_sql_timestamp();
      const std::string session_expires_at =
          support_.sql_timestamp_after_seconds(SshSessionLifetimeSeconds());
      store.TouchSecuredConnectionUser(secured_user->id, now);
      const std::string session_token = naim::RandomTokenBase64(32);
      store.InsertSecuredConnectionSession({
          naim::ComputeSha256Hex(session_token),
          secured_user->id,
          challenge->plane_name,
          session_expires_at,
          "",
          "",
          now,
      });
      store.InsertSecuredConnectionAuthLog({
          0,
          challenge->plane_name,
          secured_user->id,
          secured_user->name,
          challenge->fingerprint,
          "verify",
          "accepted",
          RequestRemoteAddress(request, support_),
          "",
          "",
          "{}",
      });
      support_.erase_pending_ssh_challenge(challenge_id);
      json payload{
          {"plane_name", challenge->plane_name},
          {"expires_at", FormatAuthApiUtcTimestamp(session_expires_at)},
          {"session_kind", "secured_ssh"},
      };
      if (issue_cookie) {
        payload["issued_cookie"] = true;
      }
      if (include_token) {
        payload["token"] = session_token;
      }
      std::map<std::string, std::string> headers;
      if (issue_cookie) {
        headers["Set-Cookie"] =
            support_.session_cookie_header(session_token, request);
      }
      return support_.build_json_response(200, payload, headers);
    }
    const auto ssh_key = store.LoadActiveUserSshKeyById(challenge->ssh_key_id);
    if (!ssh_key.has_value()) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", "SSH key not found"}},
          {});
    }
    if (!support_.verify_ssh_detached_signature(
            challenge->username, ssh_key->public_key, challenge->message,
            signature)) {
      return support_.build_json_response(
          403,
          json{{"status", "forbidden"},
               {"message", "SSH signature verification failed"}},
          {});
    }
    store.TouchUserSshKey(ssh_key->id, support_.utc_now_sql_timestamp());
    const std::string session_expires_at =
        support_.sql_timestamp_after_seconds(SshSessionLifetimeSeconds());
    const std::string session_token = support_.create_controller_session(
        store, challenge->user_id, "ssh", challenge->plane_name,
        session_expires_at);
    support_.erase_pending_ssh_challenge(challenge_id);
    json payload{
        {"plane_name", challenge->plane_name},
        {"expires_at", FormatAuthApiUtcTimestamp(session_expires_at)},
        {"session_kind", "ssh"},
    };
    if (issue_cookie) {
      payload["issued_cookie"] = true;
    }
    if (include_token) {
      payload["token"] = session_token;
    }
    std::map<std::string, std::string> headers;
    if (issue_cookie) {
      headers["Set-Cookie"] =
          support_.session_cookie_header(session_token, request);
    }
    return support_.build_json_response(200, payload, headers);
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
