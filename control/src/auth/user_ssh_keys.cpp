#include "naim/control/auth/user_ssh_keys.h"

#include "naim/control/auth/auth_payload_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_time_support.h"

namespace naim::controller {

using nlohmann::json;

UserSshKeys::UserSshKeys(naim::ControllerStore& store) : store_(store) {}

naim::UserSshKeyRecord UserSshKeys::Make(const std::string& label,
                                         const std::string& public_key) {
  naim::UserSshKeyRecord key;
  key.label = label;
  key.public_key = public_key;
  key.fingerprint = AuthSupportService().ComputeSshPublicKeyFingerprint(public_key);
  return key;
}

json UserSshKeys::List(int user_id) const {
  auto items = json::array();
  for (const auto& key : store_.LoadActiveUserSshKeys(user_id)) {
    items.push_back(AuthPayloadService().BuildSshKeyPayload(key));
  }
  return items;
}

json UserSshKeys::Add(int user_id, naim::UserSshKeyRecord key) {
  key.user_id = user_id;
  store_.InsertUserSshKey(key);
  return AuthPayloadService().BuildSshKeyPayload(
      store_.LoadActiveUserSshKeyByFingerprint(user_id, key.fingerprint).value_or(key));
}

ServiceResult UserSshKeys::Revoke(int user_id, int key_id) {
  const auto key = store_.LoadActiveUserSshKeyById(key_id);
  if (!key.has_value() || key->user_id != user_id) {
    return ServiceResult{ServiceOutcome::NotFound,
                         json{{"status", "not_found"}, {"message", "SSH key not found"}}};
  }
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  const bool revoked = store_.RevokeUserSshKey(key_id, now);
  store_.RevokeCliSessionsForUser(user_id, now);
  return ServiceResult{revoked ? ServiceOutcome::Ok : ServiceOutcome::NotFound,
                       json{{"revoked", revoked}}};
}

}  // namespace naim::controller
