#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/training/training_caller.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The access rules of the controller API for a Training operation that has no
// rule of its own. ControllerHttpRouter applies the same rules before each
// Training route; a Training operation applies them again, so that an
// internal caller also needs an identity with access.
class TrainingAccess final {
 public:
  enum class Need {
    // A browser session, or an access key with the controller:read scope.
    Read,
    // A session of an administrator or a Training operator, or an access key
    // with the training:write scope.
    TrainingChange,
    // A session of an administrator.
    AdministratorChange,
  };

  // Nothing when the caller has the access, else the Unauthorized or the
  // Forbidden result.
  static std::optional<ServiceResult> Check(ControllerStore& store,
                                            const AuthCredentials& caller,
                                            Need need);
  // A component of the controller has read access and may make Training
  // changes, but not administrator changes.
  static std::optional<ServiceResult> Check(ControllerStore& store,
                                            const TrainingCaller& caller,
                                            Need need);
  // The same check. It opens the database only for a request caller.
  static std::optional<ServiceResult> Check(const std::string& db_path,
                                            const TrainingCaller& caller,
                                            Need need);
};

}  // namespace naim::controller
