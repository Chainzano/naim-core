#include "naim/control/auth/plane_ssh_sign_in.h"

#include <algorithm>
#include <utility>

#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"

namespace naim::controller {

using composition_support::Trim;
using nlohmann::json;

namespace {

constexpr int kSessionSeconds = 60 * 60;

}  // namespace

PlaneSshSignIn::PlaneSshSignIn(naim::ControllerStore& store, const AuthSupportService& support)
    : store_(store),
      support_(support),
      challenges_(support),
      secured_connections_(store, challenges_) {}

ServiceResult PlaneSshSignIn::Challenge(const json& body, const SignInCaller& caller) {
  PendingSshChallenge request;
  request.username = Trim(body.value("username", body.value("name", std::string{})));
  request.plane_name = Trim(body.value("plane_name", std::string{}));
  request.fingerprint = Trim(body.value("fingerprint", std::string{}));
  if (request.plane_name.empty() || request.fingerprint.empty()) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                  "plane_name and fingerprint are required");
  }
  const auto plane = store_.LoadDesiredState(request.plane_name);
  if (!plane.has_value()) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "plane not found");
  }
  if (plane->secured_connection.has_value() && plane->secured_connection->enabled) {
    return secured_connections_.Challenge(*plane->secured_connection, request, caller);
  }
  return ChallengeUser(std::move(request));
}

ServiceResult PlaneSshSignIn::ChallengeUser(PendingSshChallenge request) const {
  const auto user = store_.LoadUserByUsername(request.username);
  if (!user.has_value() || user->disabled) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "user not found");
  }
  const auto key = store_.LoadActiveUserSshKeyByFingerprint(user->id, request.fingerprint);
  if (!key.has_value()) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found",
                                  "SSH key fingerprint not found for user");
  }
  request.user_id = user->id;
  request.ssh_key_id = key->id;
  request.username = user->username;
  return challenges_.Issue(std::move(request));
}

std::expected<PlaneSession, ServiceResult> PlaneSshSignIn::Verify(const std::string& challenge_id,
                                                                  const std::string& signature,
                                                                  const SignInCaller& caller) {
  if (challenge_id.empty() || signature.empty()) {
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                                  "challenge_id and signature are required"));
  }
  const auto challenge = challenges_.Find(challenge_id);
  if (!challenge.has_value()) {
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::Gone, "expired",
                                                  "SSH challenge is missing or expired"));
  }
  // The plane policy can change while the client signs the challenge.
  const auto plane = store_.LoadDesiredState(challenge->plane_name);
  const bool secured = plane && plane->secured_connection && plane->secured_connection->enabled;
  if (!plane || secured != challenge->secured_connection ||
      (secured && !std::ranges::contains(plane->secured_connection->user_ids,
                                        challenge->secured_user_id))) {
    challenges_.Close(*challenge);
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden",
                                                  "plane sign-in permission changed"));
  }
  return challenge->secured_connection ? secured_connections_.Verify(*challenge, signature, caller)
                                       : VerifyUser(*challenge, signature);
}

std::expected<PlaneSession, ServiceResult> PlaneSshSignIn::VerifyUser(
    const PendingSshChallenge& challenge, const std::string& signature) {
  const auto user = store_.LoadUserById(challenge.user_id);
  const auto key = store_.LoadActiveUserSshKeyById(challenge.ssh_key_id);
  if (!user || user->disabled || !key || key->user_id != user->id) {
    return std::unexpected(
        ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "SSH key not found"));
  }
  if (!challenges_.IsSigned(challenge, key->public_key, signature)) {
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden",
                                                  "SSH signature verification failed"));
  }
  PlaneSession session;
  session.plane_name = challenge.plane_name;
  session.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kSessionSeconds);
  session.kind = "ssh";
  session.token = support_.CreateControllerSession(store_, challenge.user_id, session.kind,
                                                   session.plane_name, session.expires_at, key->id);
  if (session.token.empty()) {
    return std::unexpected(
        ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "SSH key not found"));
  }
  store_.TouchUserSshKey(key->id, ControllerTimeSupport::UtcNowSqlTimestamp());
  challenges_.Close(challenge);
  return session;
}

}  // namespace naim::controller
