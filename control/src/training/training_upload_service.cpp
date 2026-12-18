#include "naim/control/training/training_upload_service.h"

#include <mutex>
#include <stdexcept>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_uploads.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using Json = nlohmann::json;

TrainingUploadService::TrainingUploadService(std::string db_path)
    : db_path_(std::move(db_path)) {}

std::optional<ServiceResult> TrainingUploadService::CheckAccess(
    const AuthCredentials& caller) const {
  try {
    ControllerStore store(db_path_);
    const auto user = AuthSupportService().AuthenticateControllerUserSession(store, caller);
    if (user && (user->first.role == "admin" || user->first.role == "training_operator")) {
      return std::nullopt;
    }
    return ServiceResult{ServiceOutcome::Forbidden,
                         {{"message", "Sign in as a Training operator to upload files."}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::InternalError, {{"message", error.what()}}};
  }
}

ServiceResult TrainingUploadService::List(const AuthCredentials& caller) const {
  return Run(caller, Action::List, {}, {}, Json::object());
}

ServiceResult TrainingUploadService::Create(const AuthCredentials& caller,
                                            const Json& body) const {
  return Run(caller, Action::Create, {}, {}, body);
}

ServiceResult TrainingUploadService::Read(const AuthCredentials& caller,
                                          const std::string& id) const {
  return Run(caller, Action::Read, id, {}, Json::object());
}

ServiceResult TrainingUploadService::Cancel(const AuthCredentials& caller,
                                            const std::string& id) const {
  return Run(caller, Action::Command, id, "cancel", Json::object());
}

ServiceResult TrainingUploadService::Command(const AuthCredentials& caller,
                                             const std::string& id,
                                             const std::string& action,
                                             const Json& body) const {
  return Run(caller, Action::Command, id, action, body);
}

ServiceResult TrainingUploadService::IncompleteBody() {
  return ServiceResult{ServiceOutcome::Unprocessable,
                       {{"message", "Complete the required upload fields."}}};
}

ServiceResult TrainingUploadService::Run(const AuthCredentials& caller,
                                         Action action,
                                         const std::string& id,
                                         const std::string& command,
                                         const Json& body) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    if (auto denied = CheckAccess(caller)) {
      return *denied;
    }
    ControllerStore store(db_path_);
    const auto user = AuthSupportService().AuthenticateControllerUserSession(store, caller)->first;
    const bool admin = user.role == "admin";
    TrainingUploads uploads(store, db_path_);
    switch (action) {
      case Action::List:
        return ServiceResult{ServiceOutcome::Ok, {{"uploads", uploads.List(user.id, false)}}};
      case Action::Create:
        return ServiceResult{ServiceOutcome::Created, {{"upload", uploads.Create(user.id, body)}}};
      case Action::Read:
        return ServiceResult{ServiceOutcome::Ok, {{"upload", uploads.Read(user.id, admin, id)}}};
      case Action::Command:
        return ServiceResult{ServiceOutcome::Ok,
                             {{"upload", uploads.Command(user.id, admin, id, command, body)}}};
    }
    return ServiceResult{ServiceOutcome::InternalError, {{"message", "Unknown upload action."}}};
  } catch (const Json::exception&) {
    return IncompleteBody();
  } catch (const std::out_of_range&) {
    return ServiceResult{ServiceOutcome::NotFound,
                         {{"message", "Upload not found or required fields are missing."}}};
  } catch (const std::invalid_argument& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  } catch (const std::logic_error& error) {
    return ServiceResult{ServiceOutcome::Conflict, {{"message", error.what()}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::InternalError, {{"message", error.what()}}};
  }
}

}  // namespace naim::controller
