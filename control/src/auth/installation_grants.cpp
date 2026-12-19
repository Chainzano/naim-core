#include "naim/control/auth/installation_grants.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "naim/control/auth/access_keys.h"
#include "naim/control/auth/service_account_name.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/nullable_json.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {

using composition_support::Trim;
using nlohmann::json;

namespace {

constexpr std::size_t kMaxAccounts = 16;
constexpr std::size_t kMaxPublicKeyBytes = 16384;
constexpr std::size_t kMaxExchangeIdSize = 128;
constexpr int kKeyLifetimeSeconds = 90 * 24 * 60 * 60;
constexpr int kAuditLogSize = 200;

json ApiTime(const std::string& value) {
  return ControllerTimeSupport::FormatApiUtcTimestamp(value);
}

std::string NewSecret(const std::string& prefix) {
  return prefix + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
}

}  // namespace

InstallationGrants::InstallationGrants(naim::ControllerStore& store) : store_(store) {}

bool InstallationGrants::IsFingerprint(const std::string& value) {
  return value.size() == 64 && std::ranges::all_of(value, [](unsigned char item) {
           return std::isdigit(item) || (item >= 'a' && item <= 'f');
         });
}

InstallationGrants::NewGrant InstallationGrants::Make(const Request& request) {
  const auto accounts = NormalizeAccounts(request.accounts);
  // Parse and exercise the public key before persisting an unusable grant.
  (void)naim::EncryptForRsaPublicKeyPem("{}", request.node_public_key_pem,
                                        "naim-installation-grant-validation");
  NewGrant grant;
  grant.token = NewSecret("naim_ig_");
  grant.record.token_hash = naim::ComputeSha256Hex(grant.token);
  grant.record.id = "ig-" + grant.record.token_hash.substr(0, 24);
  grant.record.plan_fingerprint = request.plan_fingerprint;
  grant.record.node_public_key_pem = request.node_public_key_pem;
  grant.record.node_key_fingerprint = naim::ComputeSha256Hex(request.node_public_key_pem);
  grant.record.account_manifest_json = accounts.dump();
  grant.record.expires_at =
      ControllerTimeSupport::SqlTimestampAfterSeconds(request.lifetime_seconds);
  return grant;
}

void InstallationGrants::Save(const NewGrant& grant, const AuditActor& actor) {
  auto record = grant.record;
  record.created_by_user_id = actor.user_id;
  store_.InsertInstallationGrant(record);
  Audit("installation_grant.create", "success", record.id, actor,
        {{"plan_fingerprint", record.plan_fingerprint},
         {"node_key_fingerprint", record.node_key_fingerprint}});
}

json InstallationGrants::List() const {
  auto items = json::array();
  for (const auto& grant : store_.LoadInstallationGrants(true)) {
    items.push_back(Payload(grant));
  }
  return items;
}

ServiceResult InstallationGrants::Create(const json& body, const AuditActor& actor) {
  Request request;
  request.plan_fingerprint = Trim(body.value("plan_fingerprint", ""));
  request.node_public_key_pem = body.value("node_public_key_pem", "");
  request.lifetime_seconds = body.value("expires_in_seconds", kMaxLifetimeSeconds);
  if (!IsFingerprint(request.plan_fingerprint) ||
      request.node_public_key_pem.size() > kMaxPublicKeyBytes ||
      request.lifetime_seconds < kMinLifetimeSeconds ||
      request.lifetime_seconds > kMaxLifetimeSeconds) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "invalid_installation_grant");
  }
  request.accounts = body.value("accounts", json::array());
  const auto grant = Make(request);
  Save(grant, actor);
  auto payload = Payload(*store_.LoadInstallationGrantById(grant.record.id));
  payload["token"] = grant.token;
  payload["token_visible_once"] = true;
  return ServiceResult{ServiceOutcome::Created, std::move(payload)};
}

ServiceResult InstallationGrants::Revoke(const std::string& id, const AuditActor& actor) {
  if (!store_.RevokeInstallationGrant(id, ControllerTimeSupport::UtcNowSqlTimestamp())) {
    Audit("installation_grant.revoke", "failure", id, actor, {{"reason", "grant_terminal"}});
    return ServiceResult::Refused(ServiceOutcome::Conflict, "grant_terminal");
  }
  Audit("installation_grant.revoke", "success", id, actor);
  return ServiceResult{ServiceOutcome::Ok, json{{"id", id}, {"status", "revoked"}}};
}

std::expected<naim::InstallationGrantRecord, ServiceResult> InstallationGrants::Open(
    const std::optional<std::string>& token, const AuditActor& installer) {
  if (!token.has_value()) {
    Audit("installation_grant.exchange", "failure", "", installer,
          {{"reason", "missing_bearer_token"}});
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden"));
  }
  auto grant = Find(token);
  if (!grant.has_value()) {
    Audit("installation_grant.exchange", "failure", "", installer,
          {{"reason", "invalid_or_expired_grant"}});
    return std::unexpected(
        ServiceResult::Refused(ServiceOutcome::Forbidden, "invalid_or_expired_grant"));
  }
  return std::move(*grant);
}

ServiceResult InstallationGrants::Exchange(const naim::InstallationGrantRecord& grant,
                                           const json& body, const AuditActor& installer) {
  const auto plan_fingerprint = Trim(body.value("plan_fingerprint", ""));
  const auto exchange_id = Trim(body.value("exchange_id", ""));
  if (plan_fingerprint != grant.plan_fingerprint || exchange_id.empty() ||
      exchange_id.size() > kMaxExchangeIdSize) {
    return RefuseExchange(grant, "grant_binding_mismatch", exchange_id, installer);
  }
  if (!grant.exchange_id.empty()) {
    if (grant.exchange_id != exchange_id) {
      return RefuseExchange(grant, "grant_already_exchanged", exchange_id, installer);
    }
    return ServiceResult{ServiceOutcome::Ok, json::parse(grant.response_envelope_json)};
  }
  const auto transaction = store_.BeginTransaction();
  AccessKeys keys(store_);
  std::vector<naim::ServiceAccountRecord> accounts;
  auto credentials = json::array();
  for (const auto& entry : json::parse(grant.account_manifest_json)) {
    auto [account, secret] = AccessKeys::NewFor(entry.at("name").get<std::string>());
    const auto existing = store_.LoadServiceAccountByName(account.name);
    if (existing) {
      account.id = existing->id;
    }
    account.owner_user_id = grant.created_by_user_id;
    account.plane_name = entry.value("plane_name", "");
    account.scopes_json = entry.at("scopes").dump();
    account.expires_at = entry.at("expires_at").get<std::string>();
    credentials.push_back({{"id", account.id},
                           {"name", account.name},
                           {"plane_name", account.plane_name},
                           {"scopes", entry.at("scopes")},
                           {"expires_at", account.expires_at},
                           {"token", secret}});
    keys.AuditIssue(existing ? "replace" : "create", account, installer);
    accounts.push_back(std::move(account));
  }
  const auto receipt = NewSecret("naim_igr_");
  const auto aad = grant.id + "\n" + grant.plan_fingerprint + "\n" + exchange_id;
  const json plaintext{{"schema", "naim.installation-credentials.v1"},
                       {"grant_id", grant.id},
                       {"plan_fingerprint", grant.plan_fingerprint},
                       {"exchange_id", exchange_id},
                       {"receipt", receipt},
                       {"accounts", std::move(credentials)}};
  const auto envelope =
      naim::EncryptForRsaPublicKeyPem(plaintext.dump(), grant.node_public_key_pem, aad);
  const json response{{"schema", "naim.installation-grant.exchange.v1"},
                      {"grant_id", grant.id},
                      {"exchange_id", exchange_id},
                      {"aad", aad},
                      {"envelope",
                       {{"algorithm", envelope.algorithm},
                        {"wrapped_key", envelope.wrapped_key_base64},
                        {"nonce", envelope.nonce_base64},
                        {"ciphertext", envelope.ciphertext_base64},
                        {"tag", envelope.tag_base64}}}};
  if (!store_.CompleteInstallationGrantExchange(
          grant.id, exchange_id, response.dump(), naim::ComputeSha256Hex(receipt),
          ControllerTimeSupport::UtcNowSqlTimestamp(), accounts)) {
    const auto current = store_.LoadActiveInstallationGrantByTokenHash(grant.token_hash);
    if (current.has_value() && current->exchange_id == exchange_id) {
      return ServiceResult{ServiceOutcome::Ok, json::parse(current->response_envelope_json)};
    }
    return ServiceResult::Refused(ServiceOutcome::Conflict, "grant_exchange_conflict");
  }
  Audit("installation_grant.exchange", "success", grant.id, installer,
        {{"exchange_id", exchange_id}});
  transaction->Commit();
  return ServiceResult{ServiceOutcome::Ok, response};
}

ServiceResult InstallationGrants::Acknowledge(const std::string& id,
                                              const std::optional<std::string>& token,
                                              const json& body, const AuditActor& installer) {
  const auto grant = Find(token);
  const auto receipt = body.value("receipt", "");
  const auto receipt_hash = naim::ComputeSha256Hex(receipt);
  if (!grant.has_value() || grant->id != id || receipt.empty() ||
      grant->receipt_hash != receipt_hash) {
    Audit("installation_grant.ack", "failure", id, installer,
          {{"reason", "invalid_grant_or_receipt"}});
    return ServiceResult::Refused(ServiceOutcome::Forbidden, "grant_ack_failed");
  }
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  RevokeInstallationKeys(*grant, installer);
  if (!store_.AcknowledgeInstallationGrant(id, receipt_hash, now)) {
    Audit("installation_grant.ack", "failure", id, installer,
          {{"reason", "concurrent_grant_transition"}});
    return ServiceResult::Refused(ServiceOutcome::Conflict, "grant_ack_conflict");
  }
  Audit("installation_grant.ack", "success", id, installer);
  return ServiceResult{ServiceOutcome::Ok, json{{"id", id}, {"status", "acknowledged"}}};
}

json InstallationGrants::AuditLog() const {
  auto items = json::array();
  for (const auto& event : store_.LoadAuthAuditEvents(std::nullopt, kAuditLogSize)) {
    items.push_back(
        {{"id", event.id},
         {"event_type", event.event_type},
         {"outcome", event.outcome},
         {"actor_user_id", event.actor_user_id > 0 ? json(event.actor_user_id) : json(nullptr)},
         {"grant_id", event.grant_id},
         {"remote_addr", event.remote_addr},
         {"detail", json::parse(event.detail_json)},
         {"created_at", ApiTime(event.created_at)}});
  }
  return items;
}

json InstallationGrants::NormalizeAccounts(const json& accounts) {
  if (!accounts.is_array() || accounts.empty() || accounts.size() > kMaxAccounts) {
    throw std::invalid_argument("accounts must contain between 1 and 16 entries");
  }
  auto normalized = json::array();
  std::set<std::string> names;
  for (const auto& item : accounts) {
    if (!item.is_object()) {
      throw std::invalid_argument("account manifest entries must be objects");
    }
    const auto name = Trim(item.value("name", ""));
    const auto plane_name = Trim(item.value("plane_name", ""));
    const auto scopes = item.value("scopes", json::array());
    if (!ServiceAccountName::IsValid(name) || !names.insert(name).second || !scopes.is_array() ||
        scopes.empty()) {
      throw std::invalid_argument("account names must be unique and scopes non-empty");
    }
    std::set<std::string> unique_scopes;
    for (const auto& scope : scopes) {
      if (!scope.is_string() || !ServiceAccountScopes().contains(scope.get<std::string>())) {
        throw std::invalid_argument("account manifest contains an unsupported scope");
      }
      unique_scopes.insert(scope.get<std::string>());
    }
    normalized.push_back(
        {{"name", name},
         {"plane_name", plane_name},
         {"scopes", unique_scopes},
         {"expires_at", item.value("expires_at", ControllerTimeSupport::SqlTimestampAfterSeconds(
                                                     kKeyLifetimeSeconds))}});
  }
  return normalized;
}

json InstallationGrants::Payload(const naim::InstallationGrantRecord& grant) {
  auto accounts = json::parse(grant.account_manifest_json, nullptr, false);
  if (!accounts.is_array()) {
    accounts = json::array();
  }
  const auto* status = !grant.revoked_at.empty()        ? "revoked"
                       : !grant.acknowledged_at.empty() ? "acknowledged"
                       : !grant.exchanged_at.empty()    ? "exchanged"
                                                        : "pending";
  return {{"id", grant.id},
          {"plan_fingerprint", grant.plan_fingerprint},
          {"node_key_fingerprint", grant.node_key_fingerprint},
          {"accounts", std::move(accounts)},
          {"status", status},
          {"expires_at", ApiTime(grant.expires_at)},
          {"created_at", ApiTime(grant.created_at)},
          {"exchanged_at", NullableJson::ApiTime(grant.exchanged_at)},
          {"acknowledged_at", NullableJson::ApiTime(grant.acknowledged_at)},
          {"revoked_at", NullableJson::ApiTime(grant.revoked_at)}};
}

std::optional<naim::InstallationGrantRecord> InstallationGrants::Find(
    const std::optional<std::string>& token) const {
  return token.has_value()
             ? store_.LoadActiveInstallationGrantByTokenHash(naim::ComputeSha256Hex(*token))
             : std::nullopt;
}

void InstallationGrants::RevokeInstallationKeys(const naim::InstallationGrantRecord& grant,
                                                const AuditActor& installer) {
  for (const auto& entry : json::parse(grant.account_manifest_json)) {
    if (!std::ranges::contains(entry.value("scopes", json::array()),
                               json("installation:reconcile"))) {
      continue;
    }
    const auto account = store_.LoadServiceAccountByName(entry.value("name", ""));
    if (account.has_value() && account->revoked_at.empty()) {
      (void)AccessKeys(store_).RevokeById(account->id, installer);
    }
  }
}

ServiceResult InstallationGrants::RefuseExchange(const naim::InstallationGrantRecord& grant,
                                                 const std::string& reason,
                                                 const std::string& exchange_id,
                                                 const AuditActor& installer) {
  Audit("installation_grant.exchange", "failure", grant.id, installer,
        {{"reason", reason}, {"exchange_id", exchange_id}});
  return ServiceResult::Refused(ServiceOutcome::Conflict, reason);
}

void InstallationGrants::Audit(const std::string& event, const std::string& outcome,
                               const std::string& grant_id, const AuditActor& actor,
                               const json& detail) {
  store_.InsertAuthAuditEvent(
      {0, event, outcome, actor.user_id, grant_id, actor.origin, actor.Detail(detail), ""});
}

}  // namespace naim::controller
