#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/audit_actor.h"

namespace naim {
class ControllerStore;
struct InteractionOwnerDataCounts;
struct ServiceAccountRecord;
}

namespace naim::controller {

// Conversations of a service account have no individual owner, so the chat
// routes refuse them. Only an administrator can count or delete them here,
// also after the account is revoked. The results contain no
// conversation content.
class ServiceConversationAdminService final {
 public:
  nlohmann::json Show(
      const naim::ControllerStore& store,
      const std::string& plane_name,
      const std::string& service_account_id) const;

  // Deletes the conversations only if there are exactly expected_sessions.
  // Throws naim::InteractionOwnerCountMismatch for a different number.
  // After an error, the records stay and the same call can run again.
  nlohmann::json Delete(
      naim::ControllerStore& store,
      const std::string& db_path,
      const std::string& plane_name,
      const std::string& service_account_id,
      int expected_sessions,
      const AuditActor& actor) const;

 private:
  static naim::ServiceAccountRecord RequireAccount(
      const naim::ControllerStore& store,
      const std::string& plane_name,
      const std::string& service_account_id);
  static std::string OwnerKind(const naim::ServiceAccountRecord& account);
  static nlohmann::json BuildPayload(
      const std::string& plane_name,
      const naim::ServiceAccountRecord& account,
      const naim::InteractionOwnerDataCounts& counts);
};

}  // namespace naim::controller
