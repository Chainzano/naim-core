#include "naim/control/auth/plane_ssh_challenges.h"

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr int kLifetimeSeconds = 5 * 60;
// The namespace of the SSH signature.
constexpr auto kPurpose = "naim-plane-auth";

}  // namespace

PlaneSshChallenges::PlaneSshChallenges(const AuthSupportService& support) : support_(support) {}

ServiceResult PlaneSshChallenges::Issue(PendingSshChallenge challenge) const {
  challenge.challenge_id = naim::RandomTokenBase64(24);
  challenge.challenge_token = naim::RandomTokenBase64(24);
  challenge.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kLifetimeSeconds);
  challenge.message = support_.BuildSshChallengeMessage(
      challenge.username, challenge.plane_name, challenge.challenge_token, challenge.expires_at);
  support_.SavePendingSshChallenge(challenge);
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"challenge_id", challenge.challenge_id},
           {"challenge_token", challenge.challenge_token},
           {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(challenge.expires_at)},
           {"message", challenge.message}}};
}

std::optional<PendingSshChallenge> PlaneSshChallenges::Find(const std::string& id) const {
  auto challenge = support_.LoadPendingSshChallenge(id);
  if (!challenge.has_value() || challenge->cli ||
      challenge->expires_at < ControllerTimeSupport::UtcNowSqlTimestamp()) {
    return std::nullopt;
  }
  return challenge;
}

bool PlaneSshChallenges::IsSigned(const PendingSshChallenge& challenge,
                                  const std::string& public_key,
                                  const std::string& signature) const {
  return support_.VerifySshDetachedSignature(challenge.username, public_key, challenge.message,
                                             signature, kPurpose);
}

void PlaneSshChallenges::Close(const PendingSshChallenge& challenge) const {
  support_.ErasePendingSshChallenge(challenge.challenge_id);
}

}  // namespace naim::controller
