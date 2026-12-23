#include "naim/control/auth/user_accounts.h"

#include <cstdint>
#include <set>
#include <utility>

#include "naim/control/auth/registration_invites.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/nullable_json.h"

namespace naim::controller {

using nlohmann::json;

namespace {

json SessionPayload(const naim::AuthSessionRecord& session) {
  // The session id is the stored token hash. It cannot authenticate.
  return json{{"id", session.token_hash},
              {"session_kind", session.session_kind},
              {"plane_name", NullableJson::Text(session.plane_name)},
              {"created_at", session.created_at},
              {"expires_at", session.expires_at},
              {"last_used_at", NullableJson::Text(session.last_used_at)}};
}

json PasskeyPayload(const naim::WebAuthnCredentialRecord& credential) {
  auto transports = json::parse(credential.transports_json, nullptr, false);
  if (!transports.is_array()) {
    transports = json::array();
  }
  return json{{"id", credential.id},
              {"credential_id", credential.credential_id},
              {"transports", std::move(transports)},
              {"created_at", credential.created_at},
              {"last_used_at", NullableJson::Text(credential.last_used_at)}};
}

}  // namespace

UserAccounts::UserAccounts(naim::ControllerStore& store) : store_(store) {}

json UserAccounts::List() const {
  auto items = json::array();
  for (const auto& user : store_.LoadUsers()) {
    items.push_back(Read(user));
  }
  return items;
}

json UserAccounts::Read(const naim::UserRecord& user) const {
  return json{{"id", user.id},
              {"username", user.username},
              {"role", user.role},
              {"disabled", user.disabled},
              {"created_at", user.created_at},
              {"updated_at", user.updated_at},
              {"last_login_at", NullableJson::Text(user.last_login_at)},
              {"passkey_count", store_.LoadWebAuthnCredentialsForUser(user.id).size()},
              {"active_session_count", store_.LoadActiveAuthSessionsForUser(user.id).size()}};
}

ServiceResult UserAccounts::ChangeAccess(const naim::UserRecord& user, const json& body,
                                         const AuditActor& actor) {
  static const std::set<std::string> kRoles{"admin", "training_operator", "user"};
  std::string role = user.role;
  bool disabled = user.disabled;
  if (!body.is_object() || (!body.contains("role") && !body.contains("disabled"))) {
    return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                  "role or disabled is required");
  }
  if (body.contains("role")) {
    if (!body.at("role").is_string() || !kRoles.contains(body.at("role").get<std::string>())) {
      return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "invalid_role",
                                    "role must be admin, training_operator or user");
    }
    role = body.at("role").get<std::string>();
  }
  if (body.contains("disabled")) {
    if (!body.at("disabled").is_boolean()) {
      return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                    "disabled must be a boolean");
    }
    disabled = body.at("disabled").get<bool>();
  }
  const auto result =
      store_.UpdateUserAccess(user.id, role, disabled, ControllerTimeSupport::UtcNowSqlTimestamp());
  if (result == naim::UserAccessUpdateResult::kLastAdministrator) {
    return ServiceResult::Refused(ServiceOutcome::Conflict, "last_administrator",
                                  "at least one active administrator is required");
  }
  if (result == naim::UserAccessUpdateResult::kNotFound) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "user not found");
  }
  Audit("user.access.update", user, actor,
        {{"previous_role", user.role},
         {"role", role},
         {"previous_disabled", user.disabled},
         {"disabled", disabled}});
  return ServiceResult{ServiceOutcome::Ok, json{{"user", Read(*store_.LoadUserById(user.id))}}};
}

json UserAccounts::Sessions(const naim::UserRecord& user) const {
  auto items = json::array();
  for (const auto& session : store_.LoadActiveAuthSessionsForUser(user.id)) {
    items.push_back(SessionPayload(session));
  }
  return items;
}

ServiceResult UserAccounts::RevokeSessions(const naim::UserRecord& user, const AuditActor& actor) {
  const int revoked =
      store_.RevokeAuthSessionsForUser(user.id, ControllerTimeSupport::UtcNowSqlTimestamp());
  Audit("user.sessions.revoke", user, actor, {{"revoked", revoked}});
  return ServiceResult{ServiceOutcome::Ok, json{{"revoked", revoked}}};
}

ServiceResult UserAccounts::RevokeSession(const naim::UserRecord& user,
                                          const std::string& session_id, const AuditActor& actor) {
  const auto session = store_.LoadActiveAuthSession(session_id);
  if (!session.has_value() || session->user_id != user.id ||
      !store_.RevokeAuthSession(session->token_hash, ControllerTimeSupport::UtcNowSqlTimestamp())) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "session not found");
  }
  Audit("user.sessions.revoke", user, actor, {{"revoked", 1}});
  return ServiceResult{ServiceOutcome::Ok, json{{"revoked", 1}}};
}

json UserAccounts::Passkeys(const naim::UserRecord& user) const {
  auto items = json::array();
  for (const auto& credential : store_.LoadWebAuthnCredentialsForUser(user.id)) {
    items.push_back(PasskeyPayload(credential));
  }
  return items;
}

naim::WebAuthnCredentialRecord UserAccounts::Passkey(const json& registration) {
  naim::WebAuthnCredentialRecord credential;
  credential.credential_id = registration.value("credentialID", std::string{});
  credential.public_key = registration.value("credentialPublicKey", std::string{});
  credential.counter = static_cast<std::uint32_t>(registration.value("counter", 0));
  credential.transports_json = registration.value("transports", json::array()).dump();
  return credential;
}

void UserAccounts::AddPasskey(const naim::UserRecord& user, const json& registration) {
  auto credential = Passkey(registration);
  credential.user_id = user.id;
  store_.InsertWebAuthnCredential(credential);
}

ServiceResult UserAccounts::DeletePasskey(const naim::UserRecord& user, int passkey_id,
                                          const AuditActor& actor) {
  if (!store_.DeleteWebAuthnCredential(user.id, passkey_id)) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "passkey not found");
  }
  Audit("user.passkey.delete", user, actor, {{"passkey_id", passkey_id}});
  return ServiceResult{ServiceOutcome::Ok, json{{"deleted", true}}};
}

ServiceResult UserAccounts::InviteToRecover(const naim::UserRecord& user, const AuditActor& actor,
                                            RegistrationInvites& invites) {
  if (user.disabled) {
    return ServiceResult::Refused(ServiceOutcome::Conflict, "user_disabled",
                                  "enable the user before account recovery");
  }
  const auto invite = invites.Create(
      actor.user_id, RegistrationInvites::kLifetimeSeconds, user.id);
  Audit("user.recovery_invite.create", user, actor, {{"invite_id", invite.record.id}});
  return ServiceResult{ServiceOutcome::Ok, json{{"invite", invites.Payload(invite)},
                                                {"token_visible_once", true}}};
}

void UserAccounts::Audit(const std::string& event, const naim::UserRecord& user,
                         const AuditActor& actor, json detail) {
  detail["target_user_id"] = user.id;
  store_.InsertAuthAuditEvent(
      {0, event, "success", actor.user_id, "", actor.origin, detail.dump(), ""});
}

}  // namespace naim::controller
