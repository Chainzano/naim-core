#include "naim/control/model/model_entry_deletion.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

ModelEntryDeletion::ModelEntryDeletion(const ModelLibraryService& library, std::string db_path)
    : library_(library), db_path_(std::move(db_path)) {}

ServiceResult ModelEntryDeletion::Delete(const AuthCredentials& caller,
                                         const std::string& model_id,
                                         const std::string& path) const {
  if (model_id.empty()) {
    return library_.DeleteEntryByPath(db_path_, path);
  }
  const auto catalog = library_.BuildPayload(db_path_);
  const auto& models = catalog.at("items");
  const auto has_id = [&](const json& item) { return item.at("id") == model_id; };
  if (std::ranges::none_of(models, has_id)) {
    return ServiceResult{ServiceOutcome::NotFound,
                         {{"status", "not_found"}, {"message", "Model not found."}}};
  }
  // Two copies of one model have the same id.
  const auto wanted = ModelLibraryService::NormalizePathString(path);
  const auto model = std::ranges::find_if(models, [&](const json& item) {
    return has_id(item) &&
           (path.empty() ||
            ModelLibraryService::NormalizePathString(item.at("path").get<std::string>()) == wanted);
  });
  if (model == models.end()) {
    return ServiceResult{ServiceOutcome::InvalidRequest,
                         {{"status", "bad_request"},
                          {"message", "model_id and path name different models"}}};
  }
  if (model->contains("source_run_id") && !model->value("sha256", std::string{}).empty()) {
    return DeleteTrained(caller, *model);
  }
  return library_.DeleteEntryByPath(db_path_, model->at("path").get<std::string>());
}

ServiceResult ModelEntryDeletion::DeleteTrained(const AuthCredentials& caller,
                                                const json& model) const {
  naim::ControllerStore store(db_path_);
  const auto user = AuthSupportService().AuthenticateControllerUserSession(store, caller);
  // The plan belongs to a person. A service account has none. A login link
  // session cannot issue the access key that this deletion needs over MCP.
  if (!user || user->second.login_link_id > 0) {
    return ServiceResult{
        ServiceOutcome::Forbidden,
        {{"status", "forbidden"},
         {"message",
          "The deletion of a training model requires an administrator who signed in without "
          "a login link."}}};
  }
  const auto actor = user->first.id;
  const auto key = caller.mcp_identity ? caller.mcp_identity->key_id : std::string{};
  const std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    const auto run = store.LoadModelTrainingRun(model.at("source_run_id"));
    if (!run) {
      throw std::out_of_range("The source training run is unavailable.");
    }
    TrainingArtifactCleanup cleanup(store);
    const auto preview =
        cleanup.Plan(json::parse(run->payload_json), "", actor, key, true, "", model.at("sha256"));
    if (preview.at("plan").at("targets").empty()) {
      return ServiceResult{ServiceOutcome::Conflict,
                           {{"code", "model_has_protected_or_unreleased_copies"},
                            {"preview", preview}}};
    }
    auto receipt = cleanup.Enqueue(preview.at("plan").at("id"), actor, key);
    receipt["run_id"] = run->id;
    return ServiceResult{ServiceOutcome::Accepted, std::move(receipt)};
  } catch (const std::out_of_range& error) {
    return ServiceResult{ServiceOutcome::NotFound,
                         {{"code", "not_found"}, {"message", error.what()}}};
  } catch (const std::invalid_argument& error) {
    return ServiceResult{ServiceOutcome::Unprocessable,
                         {{"code", "invalid_input"}, {"message", error.what()}}};
  }
}

}  // namespace naim::controller
