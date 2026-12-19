#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/audit_actor.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The access keys that a command on the server issues. They have no owner, so
// they have only their scopes. The database keeps the hash of the secret.
class AccessKeys final {
 public:
  struct Request {
    std::string name;
    // The scopes with commas between them.
    std::string scopes;
    std::string plane_name;
    std::string expires_at;
  };
  struct NewKey {
    naim::ServiceAccountRecord account;
    std::string secret;
  };

  explicit AccessKeys(naim::ControllerStore& store);

  // Makes a key and does not save it. Throws std::invalid_argument if the
  // name or a scope is wrong.
  static NewKey Make(const Request& request);

  // Saves the key and gives the stored record. replace: a key with this name
  // gets the new secret, scopes and end date; without it, the name must be free.
  naim::ServiceAccountRecord Save(const NewKey& key, bool replace, const AuditActor& actor);

  // Gives the record of the revoked key. A second call changes nothing. Throws
  // if there is no key with this name.
  naim::ServiceAccountRecord Revoke(const std::string& name, const AuditActor& actor);

 private:
  naim::ServiceAccountRecord Load(const std::string& name) const;
  void Audit(const std::string& event, const naim::ServiceAccountRecord& account,
             const AuditActor& actor);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
