#include "naim/control/auth/cli_sessions.h"

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_payload_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr int kChallengeSeconds = 5 * 60;
constexpr int kSessionSeconds = 8 * 60 * 60;
// Also the namespace of the SSH signature: a signature for another purpose is
// not valid here.
constexpr auto kPurpose = "naim-cli-auth";

}  // namespace

CliSessions::CliSessions(naim::ControllerStore& store, const AuthSupportService& support)
    : store_(store), support_(support) {}

ServiceResult CliSessions::Challenge(const std::string& host, const std::string& username,
                                     const std::string& fingerprint) const {
  const auto user = store_.LoadUserByUsername(username);
  const auto key = user && !user->disabled
                       ? store_.LoadActiveUserSshKeyByFingerprint(user->id, fingerprint)
                       : std::nullopt;
  if (!key) {
    // One answer for all causes: it does not tell which users exist.
    return ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden",
                                  "the user does not have this SSH key");
  }
  PendingSshChallenge challenge;
  challenge.challenge_id = naim::RandomTokenBase64(24);
  challenge.cli = true;
  challenge.user_id = user->id;
  challenge.ssh_key_id = key->id;
  challenge.username = user->username;
  challenge.fingerprint = fingerprint;
  challenge.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kChallengeSeconds);
  challenge.message = std::string(kPurpose) + "\n" + host + "\n" + user->username + "\n" +
                      naim::RandomTokenBase64(24) + "\n";
  support_.SavePendingSshChallenge(challenge);
  return ServiceResult{ServiceOutcome::Ok, json{{"challenge_id", challenge.challenge_id},
                                                {"message", challenge.message}}};
}

ServiceResult CliSessions::Verify(const std::string& challenge_id, const std::string& signature,
                                  const std::string& address) {
  const auto challenge = support_.TakePendingCliChallenge(challenge_id);
  if (!challenge || challenge->expires_at < ControllerTimeSupport::UtcNowSqlTimestamp()) {
    return ServiceResult::Refused(ServiceOutcome::Gone, "expired",
                                  "the challenge is missing or too old");
  }
  const auto user = store_.LoadUserById(challenge->user_id);
  const auto key = store_.LoadActiveUserSshKeyById(challenge->ssh_key_id);
  if (!user || user->disabled || !key ||
      !support_.VerifySshDetachedSignature(user->username, key->public_key, challenge->message,
                                           signature, kPurpose)) {
    return RefuseSignature(*challenge, address);
  }
  store_.TouchUserSshKey(key->id, ControllerTimeSupport::UtcNowSqlTimestamp());
  const auto expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kSessionSeconds);
  const auto token = support_.CreateControllerSession(store_, user->id, "cli", "", expires_at);
  // The end of the key or of the user ends only the sessions that exist.
  const auto present = store_.LoadUserById(user->id);
  if (!present || present->disabled || !store_.LoadActiveUserSshKeyById(key->id)) {
    store_.RevokeCliSessionsForUser(user->id, ControllerTimeSupport::UtcNowSqlTimestamp());
    return RefuseSignature(*challenge, address);
  }
  Audit(*challenge, "success", address);
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"token", token},
           {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(expires_at)},
           {"user", AuthPayloadService().BuildUserPayload(*user)}}};
}

ServiceResult CliSessions::RefuseSignature(const PendingSshChallenge& challenge,
                                           const std::string& address) {
  Audit(challenge, "failure", address);
  return ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden",
                                "the signature is not valid for an active SSH key");
}

void CliSessions::Audit(const PendingSshChallenge& challenge, const std::string& outcome,
                        const std::string& address) {
  store_.InsertAuthAuditEvent({0, "cli_session.create", outcome, challenge.user_id, "", address,
                               json{{"fingerprint", challenge.fingerprint}}.dump(), ""});
}

}  // namespace naim::controller
