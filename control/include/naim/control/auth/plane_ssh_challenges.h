#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/service_result.h"

namespace naim::controller {

// The messages that a person signs with an SSH key to open one plane. A message
// is for one sign-in and has an end time.
class PlaneSshChallenges final {
 public:
  // `support` keeps the open messages between the two requests.
  explicit PlaneSshChallenges(const AuthSupportService& support);

  // Adds the ID, the end time and the message, and gives them to the caller.
  ServiceResult Issue(PendingSshChallenge challenge) const;
  // nullopt: the message is unknown, too old or for another purpose.
  std::optional<PendingSshChallenge> Find(const std::string& id) const;
  bool IsSigned(const PendingSshChallenge& challenge, const std::string& public_key,
                const std::string& signature) const;
  // The end of a message after the sign-in.
  void Close(const PendingSshChallenge& challenge) const;

 private:
  const AuthSupportService& support_;
};

}  // namespace naim::controller
