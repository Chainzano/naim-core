#include "naim/control/auth/secured_connection_sign_in.h"

#include <algorithm>

#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

namespace {

constexpr int kSessionSeconds = 60 * 60;
constexpr auto kNoTls = "HTTPS/TLS is required for secured connection authentication";

ServiceResult RefuseWithoutTls() {
  return ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden",
                                "secured connection authentication requires HTTPS/TLS");
}

}  // namespace

SecuredConnectionSignIn::SecuredConnectionSignIn(naim::ControllerStore& store,
                                                 const PlaneSshChallenges& challenges)
    : store_(store), challenges_(challenges) {}

ServiceResult SecuredConnectionSignIn::Challenge(const naim::SecuredConnectionFeatureSpec& plane,
                                                 const PendingSshChallenge& request,
                                                 const SignInCaller& caller) {
  if (!caller.secure_transport) {
    Log("challenge", request, caller, kNoTls);
    return RefuseWithoutTls();
  }
  const auto user = store_.LoadActiveSecuredConnectionUserByFingerprint(request.fingerprint);
  if (!user.has_value()) {
    constexpr auto kUnknown = "secured connection user or fingerprint not found";
    Log("challenge", request, caller, kUnknown);
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", kUnknown);
  }
  auto challenge = request;
  challenge.secured_connection = true;
  challenge.secured_user_id = user->id;
  challenge.username = user->name;
  if (!std::ranges::contains(plane.user_ids, user->id)) {
    constexpr auto kNotAllowed = "user is not allowed for secured plane";
    Log("challenge", challenge, caller, kNotAllowed);
    return ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden", kNotAllowed);
  }
  auto issued = challenges_.Issue(challenge);
  Log("challenge", challenge, caller);
  return issued;
}

std::expected<PlaneSession, ServiceResult> SecuredConnectionSignIn::Verify(
    const PendingSshChallenge& challenge, const std::string& signature,
    const SignInCaller& caller) {
  if (!caller.secure_transport) {
    Log("verify", challenge, caller, kNoTls);
    return std::unexpected(RefuseWithoutTls());
  }
  const auto user = store_.LoadActiveSecuredConnectionUser(challenge.secured_user_id);
  if (!user.has_value()) {
    constexpr auto kUnknown = "secured connection user not found";
    Log("verify", challenge, caller, kUnknown);
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", kUnknown));
  }
  auto attempt = challenge;
  // An administrator can change the name after the challenge.
  attempt.username = user->name;
  if (!challenges_.IsSigned(challenge, user->public_key, signature)) {
    constexpr auto kNotSigned = "SSH signature verification failed";
    Log("verify", attempt, caller, kNotSigned);
    return std::unexpected(
        ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden", kNotSigned));
  }
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  const PlaneSession session{naim::RandomTokenBase64(32), challenge.plane_name,
                             ControllerTimeSupport::SqlTimestampAfterSeconds(kSessionSeconds),
                             "secured_ssh"};
  store_.TouchSecuredConnectionUser(user->id, now);
  store_.InsertSecuredConnectionSession({naim::ComputeSha256Hex(session.token), user->id,
                                         session.plane_name, session.expires_at, "", "", now});
  Log("verify", attempt, caller);
  challenges_.Close(challenge);
  return session;
}

void SecuredConnectionSignIn::Log(const std::string& event, const PendingSshChallenge& attempt,
                                  const SignInCaller& caller, const std::string& refusal) {
  store_.InsertSecuredConnectionAuthLog(
      {0, attempt.plane_name, attempt.secured_user_id, attempt.username, attempt.fingerprint, event,
       refusal.empty() ? "accepted" : "rejected", caller.address, refusal, "", "{}"});
}

}  // namespace naim::controller
