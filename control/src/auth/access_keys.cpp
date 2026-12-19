#include "naim/control/auth/access_keys.h"

#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>

#include "naim/control/auth/service_account_name.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {

AccessKeys::AccessKeys(naim::ControllerStore& store) : store_(store) {}

AccessKeys::NewKey AccessKeys::Make(const Request& request) {
  if (!ServiceAccountName::IsValid(request.name)) {
    throw std::invalid_argument(
        "access key name contains unsupported characters or the prefix key- of the MCP keys");
  }
  auto scopes = nlohmann::json::array();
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
  NewKey key;
  key.secret = NewAccessKeySecret();
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  key.account.id =
      "sa-" + naim::ComputeSha256Hex(request.name + now + key.secret).substr(0, 24);
  key.account.name = request.name;
  key.account.token_hash = naim::ComputeSha256Hex(key.secret);
  key.account.plane_name = request.plane_name;
  key.account.scopes_json = scopes.dump();
  key.account.expires_at = request.expires_at;
  return key;
}

naim::ServiceAccountRecord AccessKeys::Save(const NewKey& key, const bool replace,
                                            const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  if (replace) {
    store_.UpsertServiceAccount(key.account);
  } else {
    store_.InsertServiceAccount(key.account);
  }
  const auto account = Load(key.account.name);
  Audit("access_key.issue", account, actor);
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
  Audit("access_key.revoke", account, actor);
  const auto revoked = Load(name);
  transaction->Commit();
  return revoked;
}

naim::ServiceAccountRecord AccessKeys::Load(const std::string& name) const {
  auto account = store_.LoadServiceAccountByName(name);
  if (!account) {
    throw std::runtime_error("access key was not found");
  }
  return *account;
}

void AccessKeys::Audit(const std::string& event, const naim::ServiceAccountRecord& account,
                       const AuditActor& actor) {
  store_.InsertAuthAuditEvent(
      {0, event, "success", actor.user_id, "", actor.origin,
       nlohmann::json{{"id", account.id}, {"name", account.name}}.dump(), ""});
}

}  // namespace naim::controller
