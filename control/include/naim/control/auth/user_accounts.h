#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/audit_actor.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class RegistrationInvites;

// The administration of the users of the Controller. Each change is in the
// audit log.
class UserAccounts final {
 public:
  explicit UserAccounts(naim::ControllerStore& store);

  nlohmann::json List() const;
  nlohmann::json Read(const naim::UserRecord& user) const;
  // body.role and body.disabled. One administrator stays active.
  ServiceResult ChangeAccess(const naim::UserRecord& user, const nlohmann::json& body,
                             const AuditActor& actor);

  nlohmann::json Sessions(const naim::UserRecord& user) const;
  ServiceResult RevokeSessions(const naim::UserRecord& user, const AuditActor& actor);
  ServiceResult RevokeSession(const naim::UserRecord& user, const std::string& session_id,
                              const AuditActor& actor);

  nlohmann::json Passkeys(const naim::UserRecord& user) const;
  // `registration` is the registrationInfo of a verified WebAuthn registration.
  // The user adds it, so it is no administration and has no audit event.
  static naim::WebAuthnCredentialRecord Passkey(const nlohmann::json& registration);
  void AddPasskey(const naim::UserRecord& user, const nlohmann::json& registration);
  ServiceResult DeletePasskey(const naim::UserRecord& user, int passkey_id,
                              const AuditActor& actor);

  // Makes a registration invite with which the user adds a new passkey.
  ServiceResult InviteToRecover(const naim::UserRecord& user, const AuditActor& actor,
                                RegistrationInvites& invites);

 private:
  void Audit(const std::string& event, const naim::UserRecord& user, const AuditActor& actor,
             nlohmann::json detail);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
