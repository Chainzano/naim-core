#include "naim/control/training/training_run_storage_service.h"

#include <exception>
#include <mutex>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_access.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_ownership.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_storage_lifecycle.h"

namespace naim::controller {

using nlohmann::json;

TrainingRunStorageService::TrainingRunStorageService(std::string db_path,
                                                     TrainingSettings settings)
    : db_path_(std::move(db_path)), settings_(settings) {}

std::optional<ServiceResult> TrainingRunStorageService::CheckAccess(
    const AuthCredentials& caller,
    const std::string& run_id,
    bool change) const {
  auto result = Run(caller, run_id, change, [](ControllerStore&, const OwnedRun&) {
    return ServiceResult{ServiceOutcome::Ok, json::object()};
  });
  if (result.outcome == ServiceOutcome::Ok) {
    return std::nullopt;
  }
  return result;
}

ServiceResult TrainingRunStorageService::Nodes(const AuthCredentials& caller,
                                               const std::string& run_id) const {
  return Run(caller, run_id, false, [](ControllerStore& store, const OwnedRun& owned) {
    json result = {{"nodes", TrainingStorageNodes(store)}};
    if (owned.user.role == "admin") {
      result["stuck_releases"] = TrainingArtifacts(store).StuckWorkspaceReleases();
    }
    return ServiceResult{ServiceOutcome::Ok, std::move(result)};
  });
}

ServiceResult TrainingRunStorageService::Retention(const AuthCredentials& caller,
                                                   const std::string& run_id) const {
  return Run(caller, run_id, false, [this](ControllerStore& store, const OwnedRun& owned) {
    return ServiceResult{
        ServiceOutcome::Ok,
        {{"workspaces", TrainingStorageLifecycle(store, settings_).Retention(owned.run)}}};
  });
}

ServiceResult TrainingRunStorageService::Inspect(const AuthCredentials& caller,
                                                 const std::string& run_id,
                                                 const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    if (caller.mcp_identity) {
      return RejectKey();
    }
    return ServiceResult{
        ServiceOutcome::Accepted,
        {{"choice",
          TrainingStorageLifecycle(store, settings_).Inspect(owned.run, body.at("job_id"))}}};
  });
}

ServiceResult TrainingRunStorageService::Release(const AuthCredentials& caller,
                                                 const std::string& run_id,
                                                 const json& approval) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    if (caller.mcp_identity) {
      return RejectKey();
    }
    TrainingStorageLifecycle lifecycle(store, settings_);
    const auto plan = lifecycle.ReleaseApproved(owned.run, approval, owned.user.id);
    return ServiceResult{ServiceOutcome::Accepted,
                         {{"plan", lifecycle.Describe(owned.run, plan)}}};
  });
}

ServiceResult TrainingRunStorageService::Plan(const AuthCredentials& caller,
                                              const std::string& run_id) const {
  return Run(caller, run_id, true, [this](ControllerStore& store, const OwnedRun& owned) {
    TrainingStorageLifecycle lifecycle(store, settings_);
    const auto plan = lifecycle.Preview(owned.run, owned.user.id, owned.key_id);
    return ServiceResult{ServiceOutcome::Ok, {{"plan", lifecycle.Describe(owned.run, plan)}}};
  });
}

ServiceResult TrainingRunStorageService::Execute(const AuthCredentials& caller,
                                                 const std::string& run_id,
                                                 const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    TrainingStorageLifecycle lifecycle(store, settings_);
    const auto plan =
        lifecycle.Execute(run_id, body.at("plan_id"), owned.user.id, owned.key_id, true);
    return ServiceResult{ServiceOutcome::Accepted,
                         {{"plan", lifecycle.Describe(owned.run, plan)}}};
  });
}

ServiceResult TrainingRunStorageService::Cancel(const AuthCredentials& caller,
                                                const std::string& run_id,
                                                const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    TrainingStorageLifecycle lifecycle(store, settings_);
    const auto plan = lifecycle.Cancel(run_id, body.at("plan_id"), owned.user.id, owned.key_id);
    return ServiceResult{ServiceOutcome::Ok, {{"plan", lifecycle.Describe(owned.run, plan)}}};
  });
}

ServiceResult TrainingRunStorageService::Status(const AuthCredentials& caller,
                                                const std::string& run_id,
                                                const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    TrainingStorageLifecycle lifecycle(store, settings_);
    const auto plan = lifecycle.Status(run_id, body.at("plan_id"), owned.user.id, owned.key_id);
    return ServiceResult{ServiceOutcome::Ok, {{"plan", lifecycle.Describe(owned.run, plan)}}};
  });
}

ServiceResult TrainingRunStorageService::CleanupPlan(const AuthCredentials& caller,
                                                     const std::string& run_id,
                                                     const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    return ServiceResult{ServiceOutcome::Ok,
                         TrainingArtifactCleanup(store).Plan(
                             owned.run, body.at("keep_artifact_id"), owned.user.id, owned.key_id)};
  });
}

ServiceResult TrainingRunStorageService::CleanupExecute(const AuthCredentials& caller,
                                                        const std::string& run_id,
                                                        const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    TrainingArtifactCleanup cleanup(store);
    const auto id = body.at("plan_id").get<std::string>();
    cleanup.ReadOwned(id, run_id, owned.user.id, owned.key_id);
    return ServiceResult{ServiceOutcome::Accepted,
                         cleanup.Enqueue(id, owned.user.id, owned.key_id)};
  });
}

ServiceResult TrainingRunStorageService::CleanupStatus(const AuthCredentials& caller,
                                                       const std::string& run_id,
                                                       const json& body) const {
  return Run(caller, run_id, true, [&](ControllerStore& store, const OwnedRun& owned) {
    return ServiceResult{ServiceOutcome::Ok,
                         TrainingArtifactCleanup(store).ReadOwned(
                             body.at("plan_id"), run_id, owned.user.id, owned.key_id)};
  });
}

ServiceResult TrainingRunStorageService::Run(const AuthCredentials& caller,
                                             const std::string& run_id,
                                             bool change,
                                             const Operation& operation) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    ControllerStore store(db_path_);
    const ServiceResult not_found{ServiceOutcome::NotFound,
                                  {{"message", "Training run not found."}}};
    if (change) {
      if (auto denied =
              TrainingAccess::Check(store, caller, TrainingAccess::Need::TrainingChange)) {
        return *denied;
      }
    }
    const auto record = store.LoadModelTrainingRun(run_id);
    if (change && record) {
      const TrainingOwnership ownership(store, TrainingCaller::Request(caller));
      if (auto refused = ownership.RefuseRun(json::parse(record->payload_json))) {
        return *refused;
      }
    }
    const auto principal = AuthSupportService().AuthenticateControllerUserSession(store, caller);
    if (!record || !principal) {
      return not_found;
    }
    OwnedRun owned{json::parse(record->payload_json), principal->first,
                   caller.mcp_identity ? caller.mcp_identity->key_id : std::string{}};
    if (owned.user.role != "admin" &&
        owned.run.value("operator", json::object()).value("user_id", 0) != owned.user.id) {
      return not_found;
    }
    if (!change) {
      if (auto denied = TrainingAccess::Check(store, caller, TrainingAccess::Need::Read)) {
        return *denied;
      }
    }
    return operation(store, owned);
  } catch (const std::exception& error) {
    return {ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

ServiceResult TrainingRunStorageService::RejectKey() {
  // A key can have cleanup access. This choice needs a signed-in person.
  return {ServiceOutcome::Forbidden,
          {{"message", "Sign in to approve this workspace release."}}};
}

}  // namespace naim::controller
