#include "naim/control/auth/first_administrator.h"

#include <stdexcept>

#include "naim/control/auth/user_accounts.h"
#include "naim/control/auth/user_ssh_keys.h"

namespace naim::controller {

bool FirstAdministrator::IsNeeded() const { return store_.LoadUserCount() == 0; }

std::string FirstAdministrator::Create(const std::string& username,
                                       const std::string& public_key) const {
  if (username.empty()) {
    throw std::runtime_error("The name of the administrator is empty.");
  }
  // Before the user: a wrong key must not leave a user who cannot sign in.
  auto key = UserSshKeys::Make("naim-cli", public_key);
  const auto user = store_.CreateBootstrapAdmin(username);
  key.user_id = user.id;
  store_.InsertUserSshKey(key);
  store_.InsertAuthAuditEvent({0, "bootstrap.ssh_key", "success", user.id, "", "local-cli",
                               nlohmann::json{{"fingerprint", key.fingerprint}}.dump(), ""});
  return key.fingerprint;
}

naim::UserRecord FirstAdministrator::CreateWithPasskey(const std::string& username,
                                                       const nlohmann::json& registration) const {
  const auto user = store_.CreateBootstrapAdmin(username);
  UserAccounts(store_).AddPasskey(user, registration);
  return user;
}

}  // namespace naim::controller
