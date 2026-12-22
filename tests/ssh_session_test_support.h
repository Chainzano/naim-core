#pragma once

#include <stdexcept>
#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::test {

// A route fixture supplies an authenticated session without running SSH signing.
inline std::string OpenSshSession(ControllerStore& store, int user_id, const std::string& kind,
                                  const std::string& plane = "") {
  const std::string fingerprint = "test-ssh-session";
  auto key = store.LoadActiveUserSshKeyByFingerprint(user_id, fingerprint);
  if (!key) {
    UserSshKeyRecord record;
    record.user_id = user_id;
    record.label = "test session";
    record.public_key = "unused in route tests";
    record.fingerprint = fingerprint;
    store.InsertUserSshKey(record);
    key = store.LoadActiveUserSshKeyByFingerprint(user_id, fingerprint);
  }
  const auto token = controller::AuthSupportService().CreateControllerSession(
      store, user_id, kind, plane, std::nullopt, key.value().id);
  if (token.empty()) {
    throw std::runtime_error("cannot open the fixture's SSH session");
  }
  return token;
}

}  // namespace naim::test
