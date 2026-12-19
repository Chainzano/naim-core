#include "naim/control/auth/registration_invites.h"

#include "naim/control/auth/auth_payload_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/public_link.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

RegistrationInvites::RegistrationInvites(naim::ControllerStore& store) : store_(store) {}

RegistrationInvites::NewInvite RegistrationInvites::Create(int creator_user_id,
                                                           int lifetime_seconds,
                                                           int recovered_user_id) {
  NewInvite invite;
  invite.token = "naim_inv_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
  invite.record = store_.CreateRegistrationInvite(
      creator_user_id, naim::ComputeSha256Hex(invite.token),
      ControllerTimeSupport::SqlTimestampAfterSeconds(lifetime_seconds), recovered_user_id);
  return invite;
}

json RegistrationInvites::Payload(const NewInvite& invite) {
  auto payload = AuthPayloadService().BuildInvitePayload(invite.record);
  payload["token"] = invite.token;
  payload["registration_url"] = PublicLink("NAIM_INVITE_PATH", invite.token);
  return payload;
}

json RegistrationInvites::List() const {
  auto items = json::array();
  for (const auto& invite : store_.LoadActiveRegistrationInvites()) {
    items.push_back(AuthPayloadService().BuildInvitePayload(invite));
  }
  return items;
}

std::optional<json> RegistrationInvites::Read(const std::string& token) const {
  const auto invite = FindUsable(naim::ComputeSha256Hex(token));
  if (!invite.has_value()) {
    return std::nullopt;
  }
  auto payload = AuthPayloadService().BuildInvitePayload(*invite);
  if (invite->target_user_id > 0) {
    const auto target = store_.LoadUserById(invite->target_user_id);
    payload["username"] = target.has_value() ? json(target->username) : json(nullptr);
  }
  return payload;
}

ServiceResult RegistrationInvites::Revoke(int id) {
  const bool revoked =
      store_.RevokeRegistrationInvite(id, ControllerTimeSupport::UtcNowSqlTimestamp());
  return ServiceResult{revoked ? ServiceOutcome::Ok : ServiceOutcome::NotFound,
                       json{{"revoked", revoked}}};
}

std::expected<RegistrationInvites::Account, ServiceResult> RegistrationInvites::Open(
    const std::string& token, const std::string& username) const {
  if (token.empty()) {
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                                  "invite_token is required"));
  }
  const auto token_hash = naim::ComputeSha256Hex(token);
  const auto invite = FindUsable(token_hash);
  if (!invite.has_value()) {
    return std::unexpected(
        ServiceResult::Refused(ServiceOutcome::NotFound, "not_found",
                               "invite is missing, expired, revoked, or already used"));
  }
  if (invite->target_user_id > 0) {
    const auto target = store_.LoadUserById(invite->target_user_id);
    if (!target.has_value() || target->disabled) {
      return std::unexpected(ServiceResult::Refused(ServiceOutcome::Conflict, "conflict",
                                                    "the recovery invite user is not available"));
    }
    return Account{token_hash, target->username, target->id};
  }
  if (username.empty()) {
    return std::unexpected(ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                                  "username is required"));
  }
  if (store_.LoadUserByUsername(username).has_value()) {
    return std::unexpected(
        ServiceResult::Refused(ServiceOutcome::Conflict, "conflict", "username is already taken"));
  }
  return Account{token_hash, username, 0};
}

std::optional<naim::UserRecord> RegistrationInvites::Accept(const Account& account) {
  if (account.recovered_user_id == 0) {
    return store_.CreateInvitedUser(account.token_hash, account.username);
  }
  auto user = store_.LoadUserById(account.recovered_user_id);
  if (!user.has_value() || user->disabled ||
      !store_.MarkRegistrationInviteUsed(account.token_hash, user->id,
                                         ControllerTimeSupport::UtcNowSqlTimestamp())) {
    return std::nullopt;
  }
  return user;
}

std::optional<naim::RegistrationInviteRecord> RegistrationInvites::FindUsable(
    const std::string& token_hash) const {
  auto invite = store_.LoadRegistrationInviteByTokenHash(token_hash);
  const bool usable = invite.has_value() && invite->revoked_at.empty() && invite->used_at.empty() &&
                      invite->expires_at >= ControllerTimeSupport::UtcNowSqlTimestamp();
  return usable ? invite : std::nullopt;
}

}  // namespace naim::controller
