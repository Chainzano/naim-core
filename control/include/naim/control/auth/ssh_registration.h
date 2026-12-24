#pragma once

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/registration_invites.h"

namespace naim::controller {

class SshRegistration final {
 public:
  SshRegistration(ControllerStore& store, const AuthSupportService& support,
                  const PublicLinks& links)
      : store_(store), support_(support), invites_(store, links) {}

  ServiceResult Begin(const std::string& host, const std::string& username,
                      const std::string& token, const std::string& public_key) const;
  ServiceResult Finish(const std::string& host, const std::string& id, const std::string& signature,
                       const std::string& address) const;

 private:
  ControllerStore& store_;
  const AuthSupportService& support_;
  RegistrationInvites invites_;
};

}  // namespace naim::controller
