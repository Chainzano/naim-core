#pragma once

#include "naim/control/auth/audit_actor.h"

namespace naim {
class ControllerStore;
struct UserRecord;
}

namespace naim::controller {

// Gives and takes the role of a training operator. An administrator keeps the
// administrator role.
class TrainingOperators final {
 public:
  explicit TrainingOperators(naim::ControllerStore& store);

  // false: the user is an administrator or does not exist.
  bool Set(const naim::UserRecord& user, bool enabled, const AuditActor& actor);

  static const char* RoleName(bool enabled);

 private:
  naim::ControllerStore& store_;
};

}  // namespace naim::controller
