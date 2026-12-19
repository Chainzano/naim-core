#pragma once

#include <expected>
#include <string>

#include "naim/control/auth/plane_session.h"
#include "naim/control/auth/plane_ssh_challenges.h"
#include "naim/control/auth/sign_in_caller.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The sign-in to a plane with secured connections. Only the users that the plane
// names can open it, and only over TLS. The log has each attempt.
class SecuredConnectionSignIn final {
 public:
  SecuredConnectionSignIn(naim::ControllerStore& store, const PlaneSshChallenges& challenges);

  // `request`: the plane, the fingerprint and the name that the caller gave.
  ServiceResult Challenge(const naim::SecuredConnectionFeatureSpec& plane,
                          const PendingSshChallenge& request, const SignInCaller& caller);
  std::expected<PlaneSession, ServiceResult> Verify(const PendingSshChallenge& challenge,
                                                    const std::string& signature,
                                                    const SignInCaller& caller);

 private:
  // Writes one attempt to the log. `attempt` has the plane, the user and the key.
  void Log(const std::string& event, const PendingSshChallenge& attempt, const SignInCaller& caller,
           const std::string& refusal = "");

  naim::ControllerStore& store_;
  const PlaneSshChallenges& challenges_;
};

}  // namespace naim::controller
