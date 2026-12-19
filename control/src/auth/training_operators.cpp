#include "naim/control/auth/training_operators.h"

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {

TrainingOperators::TrainingOperators(naim::ControllerStore& store) : store_(store) {}

bool TrainingOperators::Set(const naim::UserRecord& user, bool enabled, const AuditActor& actor) {
  const auto transaction = store_.BeginTransaction();
  if (!store_.SetTrainingOperator(user.id, enabled)) {
    return false;
  }
  store_.InsertAuthAuditEvent({0, "user.training_role", "success", actor.user_id, "",
                               actor.origin,
                               nlohmann::json{{"target_user_id", user.id},
                                              {"username", user.username},
                                              {"previous_role", user.role},
                                              {"role", RoleName(enabled)}}
                                   .dump(),
                               ""});
  transaction->Commit();
  return true;
}

const char* TrainingOperators::RoleName(bool enabled) {
  return enabled ? "training_operator" : "user";
}

}  // namespace naim::controller
