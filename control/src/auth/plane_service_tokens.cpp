#include "naim/control/auth/plane_service_tokens.h"

#include <nlohmann/json.hpp>

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {

PlaneServiceTokens::PlaneServiceTokens(naim::ControllerStore& store) : store_(store) {}

std::string PlaneServiceTokens::NewToken() {
  return naim::ComputeSha256Hex(naim::RandomTokenBase64(32));
}

bool PlaneServiceTokens::Save(const std::string& plane, const std::string& service,
                              const std::string& token, const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  if (!store_.LoadPlane(plane)) {
    return false;
  }
  store_.UpsertControllerSetting(SettingKey(plane, service), token);
  Audit("plane_service_token.issue", plane, service, actor);
  transaction->Commit();
  return true;
}

bool PlaneServiceTokens::Revoke(const std::string& plane, const std::string& service,
                                const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  if (!store_.DeleteControllerSetting(SettingKey(plane, service))) {
    return false;
  }
  Audit("plane_service_token.revoke", plane, service, actor);
  transaction->Commit();
  return true;
}

std::optional<std::string> PlaneServiceTokens::Load(const std::string& plane,
                                                    const std::string& service) const {
  return store_.LoadControllerSetting(SettingKey(plane, service));
}

std::string PlaneServiceTokens::SettingKey(const std::string& plane, const std::string& service) {
  return naim::ControllerStore::PlaneServiceTokenPrefix(plane) + service;
}

void PlaneServiceTokens::Audit(const std::string& event, const std::string& plane,
                               const std::string& service, const AuditActor& actor) {
  store_.InsertAuthAuditEvent(
      {0, event, "success", actor.user_id, "", actor.origin,
       nlohmann::json{{"plane", plane}, {"service", service}}.dump(), ""});
}

}  // namespace naim::controller
