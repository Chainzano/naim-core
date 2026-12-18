#include "naim/control/training/training_access.h"

#include "naim/control/auth/auth_support_service.h"

namespace naim::controller {

std::optional<ServiceResult> TrainingAccess::Check(ControllerStore& store,
                                                   const AuthCredentials& caller,
                                                   Need need) {
  const AuthSupportService auth;
  const auto user = auth.AuthenticateControllerUserSession(store, caller);
  if (user) {
    const auto& role = user->first.role;
    if (need == Need::Read || role == "admin" ||
        (need == Need::TrainingChange && role == "training_operator")) {
      return std::nullopt;
    }
    return ServiceResult{
        ServiceOutcome::Forbidden,
        {{"status", "forbidden"},
         {"message", "administrator role required for control-plane changes"}}};
  }
  const char* scope = need == Need::Read             ? "controller:read"
                      : need == Need::TrainingChange ? "training:write"
                                                     : nullptr;
  if (scope != nullptr && auth.AuthenticateControllerServiceAccount(store, caller, scope)) {
    return std::nullopt;
  }
  return ServiceResult{ServiceOutcome::Unauthorized,
                       {{"status", "unauthorized"}, {"message", "authentication required"}}};
}

}  // namespace naim::controller
