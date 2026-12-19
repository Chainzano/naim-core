#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/audit_actor.h"

namespace naim {
class ControllerStore;
}

namespace naim::controller {

// The bearer tokens that the controller sends to the HTTP services of a plane
// (skills.programs.services). A service has one token. The audit log and the
// results never contain a token, only Load gives it.
class PlaneServiceTokens final {
 public:
  explicit PlaneServiceTokens(naim::ControllerStore& store);

  static std::string NewToken();

  // Save and Revoke write the change and its audit record in one transaction.
  // Save replaces the token of the service. false: the plane does not exist.
  bool Save(const std::string& plane, const std::string& service, const std::string& token,
            const AuditActor& actor);
  // false: the service had no token.
  bool Revoke(const std::string& plane, const std::string& service, const AuditActor& actor);
  std::optional<std::string> Load(const std::string& plane, const std::string& service) const;

 private:
  static std::string SettingKey(const std::string& plane, const std::string& service);
  void Audit(const std::string& event, const std::string& plane, const std::string& service,
             const AuditActor& actor);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
