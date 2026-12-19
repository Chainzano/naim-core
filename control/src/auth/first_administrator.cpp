#include "naim/control/auth/first_administrator.h"

#include <nlohmann/json.hpp>
#include <stdexcept>

#include "naim/control/auth/auth_support_service.h"

namespace naim::controller {

std::string FirstAdministrator::Create(const std::string& username,
                                       const std::string& public_key) const {
  if (username.empty()) {
    throw std::runtime_error("The name of the administrator is empty.");
  }
  // Before the user: a wrong key must not leave a user who cannot sign in.
  const auto fingerprint = AuthSupportService().ComputeSshPublicKeyFingerprint(public_key);
  const auto user = store_.CreateBootstrapAdmin(username);
  store_.InsertUserSshKey({0, user.id, "naim-cli", public_key, fingerprint, "", "", ""});
  store_.InsertAuthAuditEvent({0, "bootstrap.ssh_key", "success", user.id, "", "local-cli",
                               nlohmann::json{{"fingerprint", fingerprint}}.dump(), ""});
  return fingerprint;
}

}  // namespace naim::controller
