#pragma once

#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Sessions of naim-cli. A user signs a message of the controller with one of
// the own SSH keys and gets a session with the rights of the user.
class CliSessions final {
 public:
  // `support` keeps the open messages between the two requests.
  CliSessions(naim::ControllerStore& store, const AuthSupportService& support);

  // Gives the message to sign. `host`: the name of this controller. naim-cli
  // compares it with the address that it uses, so another server cannot use the
  // message to sign in here.
  ServiceResult Challenge(const std::string& host, const std::string& username,
                          const std::string& fingerprint) const;
  // Gives the session. Each message has one attempt.
  ServiceResult Verify(const std::string& challenge_id, const std::string& signature,
                       const std::string& address);

 private:
  ServiceResult RefuseSignature(const PendingSshChallenge& challenge, const std::string& address);
  void Audit(const PendingSshChallenge& challenge, const std::string& outcome,
             const std::string& address);

  naim::ControllerStore& store_;
  const AuthSupportService& support_;
};

}  // namespace naim::controller
