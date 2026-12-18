#include "naim/control/training/training_controller_link_service.h"

#include <stdexcept>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using Json = nlohmann::json;

TrainingControllerLinkService::TrainingControllerLinkService(std::string db_path)
    : db_path_(std::move(db_path)) {}

std::optional<ServiceResult> TrainingControllerLinkService::CheckAccess(
    const AuthCredentials& caller) const {
  try {
    ControllerStore store(db_path_);
    store.Initialize();
    const auto user = AuthSupportService().AuthenticateControllerUserSession(store, caller);
    if (!user) {
      return ServiceResult{
          ServiceOutcome::Unauthorized,
          {{"message", "Sign in as an administrator to manage controller links."}}};
    }
    if (user->first.role != "admin") {
      return ServiceResult{
          ServiceOutcome::Forbidden,
          {{"message", "Administrator access is required for controller links."}}};
    }
    return std::nullopt;
  } catch (const std::exception&) {
    return ServiceResult{
        ServiceOutcome::Unavailable,
        {{"message", "The controller link is unavailable. Check its address, trust and connection."}}};
  }
}

ServiceResult TrainingControllerLinkService::List(const AuthCredentials& caller) const {
  return Run(caller, Action::List, {}, Json::object());
}

ServiceResult TrainingControllerLinkService::Identity(const AuthCredentials& caller) const {
  return Run(caller, Action::Identity, {}, Json::object());
}

ServiceResult TrainingControllerLinkService::Approve(const AuthCredentials& caller,
                                                     const Json& approval) const {
  return Run(caller, Action::Approve, {}, approval);
}

ServiceResult TrainingControllerLinkService::Revoke(const AuthCredentials& caller,
                                                    const std::string& fingerprint) const {
  return Run(caller, Action::Revoke, fingerprint, Json::object());
}

ServiceResult TrainingControllerLinkService::Check(const AuthCredentials& caller,
                                                   const std::string& fingerprint) const {
  return Run(caller, Action::Check, fingerprint, Json::object());
}

ServiceResult TrainingControllerLinkService::InvalidApproval() {
  return ServiceResult{ServiceOutcome::Unprocessable,
                       {{"message", "The controller approval has invalid or missing fields."}}};
}

ServiceResult TrainingControllerLinkService::Run(const AuthCredentials& caller,
                                                 Action action,
                                                 const std::string& fingerprint,
                                                 const Json& approval) const {
  if (auto denied = CheckAccess(caller)) {
    return *denied;
  }
  try {
    ControllerStore store(db_path_);
    store.Initialize();
    const auto user = AuthSupportService().AuthenticateControllerUserSession(store, caller)->first;
    TrainingControllerLink link(db_path_);
    switch (action) {
      case Action::List:
        return ServiceResult{ServiceOutcome::Ok, {{"peers", link.Peers()}}};
      case Action::Identity:
        return ServiceResult{ServiceOutcome::Ok, {{"identity", link.PublicIdentity()}}};
      case Action::Approve:
        return ServiceResult{ServiceOutcome::Created,
                             {{"peer", link.Approve(approval, user.username)}}};
      case Action::Revoke:
        link.Revoke(fingerprint, user.username);
        return ServiceResult{ServiceOutcome::Ok, {{"revoked", true}}};
      case Action::Check: {
        const auto available =
            link.Exchange(fingerprint, {{"action", "capabilities"}}).at("payload");
        if (available.contains("error")) {
          return ServiceResult{ServiceOutcome::Conflict, {{"message", available.at("error")}}};
        }
        store.UpsertControllerSetting("training.controller-capabilities." + fingerprint,
                                      available.dump());
        return ServiceResult{ServiceOutcome::Ok, {{"connection", available}}};
      }
    }
    throw std::logic_error("unknown controller link action");
  } catch (const Json::exception&) {
    return InvalidApproval();
  } catch (const std::invalid_argument& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  } catch (const std::exception&) {
    return ServiceResult{
        ServiceOutcome::Unavailable,
        {{"message", "The controller link is unavailable. Check its address, trust and connection."}}};
  }
}

}  // namespace naim::controller
