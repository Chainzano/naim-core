#include "naim/control/auth/ssh_registration.h"

#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {
namespace {

constexpr auto kPurpose = "naim-ssh-register";
constexpr int kLifetimeSeconds = 300;

ServiceResult InvalidKey() {
  return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                "Supply a single SSH public key.");
}

}  // namespace

ServiceResult SshRegistration::Begin(const std::string& host, const std::string& username,
                                     const std::string& token,
                                     const std::string& public_key) const {
  const auto account = invites_.Open(token, username);
  if (!account) {
    return account.error();
  }
  if (username != account->username || username.empty() || username.starts_with('#') ||
      username.size() > 255 ||
      username.find_first_of(" \t\r\n,*!?[]\\") != std::string::npos ||
      username.find('\0') != std::string::npos) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                  "Supply the local account name for this invitation.");
  }
  if (public_key.size() > 16384 || public_key.find_first_of("\r\n") != std::string::npos ||
      public_key.find('\0') != std::string::npos ||
      !(public_key.starts_with("ssh-") || public_key.starts_with("ecdsa-") ||
        public_key.starts_with("sk-"))) {
    return InvalidKey();
  }
  PendingSshChallenge challenge;
  try {
    challenge.fingerprint = support_.ComputeSshPublicKeyFingerprint(public_key);
  } catch (const std::runtime_error&) {
    return InvalidKey();
  }
  challenge.cli = true;
  challenge.username = username;
  challenge.user_id = account->recovered_user_id;
  challenge.registration_key = public_key;
  challenge.registration_hash = account->token_hash;
  challenge.registration_host = host;
  challenge.registration_store = store_.db_path();
  challenge.challenge_id = RandomTokenBase64(24);
  challenge.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kLifetimeSeconds);
  challenge.message = std::string(kPurpose) + "\n" + host + "\n" + username + "\n" +
                      challenge.fingerprint + "\n" + account->token_hash + "\n" +
                      challenge.challenge_id + "\n";
  support_.SavePendingSshChallenge(challenge);
  return {ServiceOutcome::Ok,
          {{"challenge_id", challenge.challenge_id}, {"message", challenge.message}}};
}

ServiceResult SshRegistration::Finish(const std::string& host, const std::string& id,
                                      const std::string& signature,
                                      const std::string& address) const {
  const auto challenge = support_.TakePendingCliChallenge(id, true);
  if (!challenge || challenge->expires_at <= ControllerTimeSupport::UtcNowSqlTimestamp() ||
      challenge->registration_host != host || challenge->registration_store != store_.db_path()) {
    return ServiceResult::Refused(ServiceOutcome::Gone, "expired", "Request a new challenge.");
  }
  if (!support_.VerifySshDetachedSignature(challenge->username, challenge->registration_key,
                                           challenge->message, signature, kPurpose)) {
    return ServiceResult::Refused(ServiceOutcome::Forbidden, "forbidden", "Invalid signature.");
  }
  UserSshKeyRecord key;
  key.user_id = challenge->user_id;
  key.label = "naim-cli";
  key.public_key = challenge->registration_key;
  key.fingerprint = challenge->fingerprint;
  const auto user =
      invites_.Accept({challenge->registration_hash, challenge->username, challenge->user_id}, key);
  if (!user) {
    return ServiceResult::Refused(ServiceOutcome::Conflict, "conflict",
                                  "The invitation, account or key is no longer available.");
  }
  store_.InsertAuthAuditEvent({0, key.user_id ? "ssh_key.recover" : "ssh_key.register", "success",
                               user->id, "", address,
                               nlohmann::json{{"fingerprint", key.fingerprint}}.dump(), ""});
  return {
      ServiceOutcome::Ok,
      {{"status", "registered"}, {"username", user->username}, {"fingerprint", key.fingerprint}}};
}

}  // namespace naim::controller
