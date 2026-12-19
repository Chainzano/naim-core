#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/audit_actor.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The access keys of the Controller. The database keeps the hash of the secret,
// so only the result of a new key or a new secret has it.
//
// A command on the server issues a key without an owner, which has only its
// scopes (Make, Save, Revoke). An administrator or a service makes a key with
// an owner through the API (Create, Rotate, RevokeById).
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

  // A new secret with an ID for the key with this name. It has no scopes.
  static NewKey NewFor(const std::string& name);

  // Makes a key and does not save it. Throws std::invalid_argument if the
  // name or a scope is wrong.
  static NewKey Make(const Request& request);

  // Saves the key and gives the stored record. replace: a key with this name
  // gets the new secret, scopes and end date; without it, the name must be free.
  naim::ServiceAccountRecord Save(const NewKey& key, bool replace, const AuditActor& actor);

  // Gives the record of the revoked key. A second call changes nothing. Throws
  // if there is no key with this name.
  naim::ServiceAccountRecord Revoke(const std::string& name, const AuditActor& actor);

  // The keys that are not revoked.
  nlohmann::json List() const;
  // body.ensure: a key with this name gets the new secret, scopes and end date.
  // The user of the actor is the owner of the key.
  ServiceResult Create(const nlohmann::json& body, const AuditActor& actor);
  // Only the owner of an MCP key makes a new secret of it, with McpKeys.
  ServiceResult Rotate(const std::string& id, const AuditActor& actor);
  ServiceResult RevokeById(const std::string& id, const AuditActor& actor);

  // change: create, replace or rotate. The event has the scopes, but no secret.
  void AuditIssue(const std::string& change, const naim::ServiceAccountRecord& account,
                  const AuditActor& actor);

 private:
  static bool IsScope(const nlohmann::json& scope);
  static nlohmann::json Payload(const naim::ServiceAccountRecord& account);
  // The secret is in this payload only.
  static nlohmann::json SecretPayload(const naim::ServiceAccountRecord& account,
                                      const std::string& secret);
  naim::ServiceAccountRecord Load(const std::string& name) const;
  void Audit(const std::string& event, const naim::ServiceAccountRecord& account,
             const AuditActor& actor, nlohmann::json detail);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
