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

std::optional<ServiceResult> TrainingAccess::Check(ControllerStore& store,
                                                   const TrainingCaller& caller,
                                                   Need need) {
  if (caller.credentials()) {
    return Check(store, *caller.credentials(), need);
  }
  if (need != Need::AdministratorChange) {
    return std::nullopt;
  }
  return ServiceResult{
      ServiceOutcome::Forbidden,
      {{"status", "forbidden"},
       {"message", "administrator role required for control-plane changes"}}};
}

std::optional<ServiceResult> TrainingAccess::Check(const std::string& db_path,
                                                   const TrainingCaller& caller,
                                                   Need need) {
  if (!caller.credentials() && need != Need::AdministratorChange) {
    return std::nullopt;
  }
  ControllerStore store(db_path);
  return Check(store, caller, need);
}

}  // namespace naim::controller
