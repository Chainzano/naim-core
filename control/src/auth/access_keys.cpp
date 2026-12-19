#include "naim/control/auth/access_keys.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "naim/control/auth/service_account_name.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/nullable_json.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr int kLifetimeSeconds = 365 * 24 * 60 * 60;

}  // namespace

AccessKeys::AccessKeys(naim::ControllerStore& store) : store_(store) {}

AccessKeys::NewKey AccessKeys::NewFor(const std::string& name) {
  NewKey key;
  key.secret = NewAccessKeySecret();
  key.account.id = "sa-" + naim::ComputeSha256Hex(
                               name + ControllerTimeSupport::UtcNowSqlTimestamp() + key.secret)
                               .substr(0, 24);
  key.account.name = name;
  key.account.token_hash = naim::ComputeSha256Hex(key.secret);
  return key;
}

AccessKeys::NewKey AccessKeys::Make(const Request& request) {
  if (!ServiceAccountName::IsValid(request.name)) {
    throw std::invalid_argument(
        "access key name contains unsupported characters or the prefix key- of the MCP keys");
  }
  auto scopes = json::array();
  std::istringstream input(request.scopes);
  for (std::string scope; std::getline(input, scope, ',');) {
    if (!ServiceAccountScopes().contains(scope)) {
      throw std::invalid_argument("unsupported access key scope: " + scope);
    }
    scopes.push_back(scope);
  }
  if (scopes.empty()) {
    throw std::invalid_argument("at least one access key scope is required");
  }
  auto key = NewFor(request.name);
  key.account.plane_name = request.plane_name;
  key.account.scopes_json = scopes.dump();
  key.account.expires_at = request.expires_at;
  return key;
}

naim::ServiceAccountRecord AccessKeys::Save(const NewKey& key, const bool replace,
                                            const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  const bool replaced = replace && store_.LoadServiceAccountByName(key.account.name).has_value();
  if (replace) {
    store_.UpsertServiceAccount(key.account);
  } else {
    store_.InsertServiceAccount(key.account);
  }
  const auto account = Load(key.account.name);
  AuditIssue(replaced ? "replace" : "create", account, actor);
  transaction->Commit();
  return account;
}

naim::ServiceAccountRecord AccessKeys::Revoke(const std::string& name, const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  const auto account = Load(name);
  if (!account.revoked_at.empty()) {
    return account;
  }
  if (!store_.RevokeServiceAccount(account.id, ControllerTimeSupport::UtcNowSqlTimestamp())) {
    throw std::runtime_error("access key could not be revoked");
  }
  Audit("access_key.revoke", account, actor, json::object());
  const auto revoked = Load(name);
  transaction->Commit();
  return revoked;
}

json AccessKeys::List() const {
  auto items = json::array();
  for (const auto& account : store_.LoadServiceAccounts(false)) {
    items.push_back(Payload(account));
  }
  return items;
}

ServiceResult AccessKeys::Create(const json& body, const AuditActor& actor) {
  const auto name = composition_support::Trim(body.value("name", ""));
  const auto plane_name = composition_support::Trim(body.value("plane_name", ""));
  const auto scopes = body.value("scopes", json::array());
  if (ServiceAccountName::IsMcpKey(name)) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "reserved_service_account_name",
                                  "The prefix key- belongs to the MCP keys. Use another name.");
  }
  if (!ServiceAccountName::IsValid(name) || !scopes.is_array() || scopes.empty()) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "invalid_service_account",
                                  "name and at least one scope are required");
  }
  if (!std::ranges::all_of(scopes, IsScope)) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "invalid_service_account_scope");
  }
  auto key = NewFor(name);
  key.account.owner_user_id = actor.user_id;
  key.account.plane_name = plane_name;
  key.account.scopes_json = scopes.dump();
  key.account.expires_at =
      body.value("expires_at", ControllerTimeSupport::SqlTimestampAfterSeconds(kLifetimeSeconds));
  const bool ensure = body.value("ensure", false);
  auto payload = SecretPayload(Save(key, ensure, actor), key.secret);
  payload["ensured"] = ensure;
  return ServiceResult{ensure ? ServiceOutcome::Ok : ServiceOutcome::Created, std::move(payload)};
}

ServiceResult AccessKeys::Rotate(const std::string& id, const AuditActor& actor) {
  const auto account = store_.LoadServiceAccountById(id);
  if (!account.has_value()) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found");
  }
  if (ServiceAccountName::IsMcpKey(account->name)) {
    return ServiceResult::Refused(
        ServiceOutcome::Forbidden, "mcp_key_owner_required",
        "This is an MCP key. Only its owner makes a new secret, with the operations "
        "of the MCP keys.");
  }
  const auto secret = NewAccessKeySecret();
  const auto transaction = store_.BeginTransaction();
  if (!store_.RotateServiceAccount(id, naim::ComputeSha256Hex(secret),
                                   ControllerTimeSupport::UtcNowSqlTimestamp())) {
    return ServiceResult::Refused(ServiceOutcome::Conflict, "service_account_revoked");
  }
  const auto rotated = *store_.LoadServiceAccountById(id);
  AuditIssue("rotate", rotated, actor);
  transaction->Commit();
  return ServiceResult{ServiceOutcome::Ok, SecretPayload(rotated, secret)};
}

ServiceResult AccessKeys::RevokeById(const std::string& id, const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  if (!store_.RevokeServiceAccount(id, ControllerTimeSupport::UtcNowSqlTimestamp())) {
    return ServiceResult::Refused(ServiceOutcome::Conflict, "service_account_revoked");
  }
  const auto revoked = *store_.LoadServiceAccountById(id);
  Audit("access_key.revoke", revoked, actor, json::object());
  transaction->Commit();
  return ServiceResult{ServiceOutcome::Ok, Payload(revoked)};
}

bool AccessKeys::IsScope(const json& scope) {
  return scope.is_string() && ServiceAccountScopes().contains(scope.get<std::string>());
}

json AccessKeys::Payload(const naim::ServiceAccountRecord& account) {
  auto scopes = json::parse(account.scopes_json, nullptr, false);
  if (!scopes.is_array()) {
    scopes = json::array();
  }
  return json{{"id", account.id},
              {"name", account.name},
              {"plane_name", account.plane_name},
              {"scopes", std::move(scopes)},
              {"expires_at", account.expires_at},
              {"created_at", account.created_at},
              {"rotated_at", NullableJson::Text(account.rotated_at)},
              {"revoked_at", NullableJson::Text(account.revoked_at)},
              {"last_used_at", NullableJson::Text(account.last_used_at)}};
}

json AccessKeys::SecretPayload(const naim::ServiceAccountRecord& account,
                               const std::string& secret) {
  auto payload = Payload(account);
  payload["token"] = secret;
  payload["token_visible_once"] = true;
  return payload;
}

naim::ServiceAccountRecord AccessKeys::Load(const std::string& name) const {
  auto account = store_.LoadServiceAccountByName(name);
  if (!account) {
    throw std::runtime_error("access key was not found");
  }
  return *account;
}

void AccessKeys::AuditIssue(const std::string& change, const naim::ServiceAccountRecord& account,
                            const AuditActor& actor) {
  Audit("access_key.issue", account, actor,
        {{"change", change}, {"scopes", json::parse(account.scopes_json)}});
}

void AccessKeys::Audit(const std::string& event, const naim::ServiceAccountRecord& account,
                       const AuditActor& actor, json detail) {
  detail["id"] = account.id;
  detail["name"] = account.name;
  if (!actor.key_id.empty()) {
    detail["actor_key_id"] = actor.key_id;
  }
  store_.InsertAuthAuditEvent(
      {0, event, "success", actor.user_id, "", actor.origin, detail.dump(), ""});
}

}  // namespace naim::controller
