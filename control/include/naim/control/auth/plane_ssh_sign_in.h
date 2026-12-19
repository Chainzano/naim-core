#pragma once

#include <expected>
#include <nlohmann/json.hpp>
#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/plane_session.h"
#include "naim/control/auth/plane_ssh_challenges.h"
#include "naim/control/auth/secured_connection_sign_in.h"
#include "naim/control/auth/sign_in_caller.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The sign-in to one plane with an SSH key: the caller gets a message, signs it
// and gets a session for this plane. A plane with secured connections accepts
// only their users, another plane the users of the controller.
class PlaneSshSignIn final {
 public:
  PlaneSshSignIn(naim::ControllerStore& store, const AuthSupportService& support);
  PlaneSshSignIn(const PlaneSshSignIn&) = delete;
  PlaneSshSignIn& operator=(const PlaneSshSignIn&) = delete;

  // The body has plane_name, fingerprint and username (or name).
  ServiceResult Challenge(const nlohmann::json& body, const SignInCaller& caller);
  std::expected<PlaneSession, ServiceResult> Verify(const std::string& challenge_id,
                                                    const std::string& signature,
                                                    const SignInCaller& caller);

 private:
  ServiceResult ChallengeUser(PendingSshChallenge request) const;
  std::expected<PlaneSession, ServiceResult> VerifyUser(const PendingSshChallenge& challenge,
                                                        const std::string& signature);

  naim::ControllerStore& store_;
  const AuthSupportService& support_;
  const PlaneSshChallenges challenges_;
  SecuredConnectionSignIn secured_connections_;
};

}  // namespace naim::controller
