#include "naim/control/training/training_credential_service.h"

#include <mutex>
#include <stdexcept>
#include <utility>

#include "naim/control/training/training_access.h"
#include "naim/control/training/training_credentials.h"
#include "naim/control/training/training_ownership.h"
#include "naim/control/training/training_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

TrainingCredentialService::TrainingCredentialService(
    std::string db_path, const HuggingFaceSettings& hugging_face)
    : db_path_(std::move(db_path)), hugging_face_(hugging_face) {}

ServiceResult TrainingCredentialService::List(const AuthCredentials& caller) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    ControllerStore store(db_path_);
    if (auto denied = TrainingAccess::Check(store, caller, TrainingAccess::Need::Read)) {
      return *denied;
    }
    if (!TrainingOwnership(store, TrainingCaller::Request(caller)).CanChangeTraining()) {
      return ServiceResult{
          ServiceOutcome::Forbidden,
          {{"message", "Sign in as a Training operator to list source credentials."}}};
    }
    return ServiceResult{ServiceOutcome::Ok, {{"profiles", TrainingCredentialProfiles(store)}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

ServiceResult TrainingCredentialService::Save(const AuthCredentials& caller,
                                              const std::string& profile_id,
                                              const nlohmann::json& body) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    ControllerStore store(db_path_);
    if (auto denied =
            TrainingAccess::Check(store, caller, TrainingAccess::Need::AdministratorChange)) {
      return *denied;
    }
    if (body.at("id").get<std::string>() != profile_id) {
      throw std::invalid_argument("The profile ID must match its address.");
    }
    return ServiceResult{ServiceOutcome::Ok,
                         {{"profile", SaveTrainingCredentialProfile(store, body, hugging_face_)}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

}  // namespace naim::controller
