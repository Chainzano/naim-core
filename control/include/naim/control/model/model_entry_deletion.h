#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/model/model_library_service.h"
#include "naim/control/training/training_artifact_cleanup.h"

namespace naim::controller {

// Deletes a model of the library by its id or by its path.
class ModelEntryDeletion final {
 public:
  ModelEntryDeletion(const ModelLibraryService& library, std::string db_path);

  // One of `model_id` and `path` can be empty. Both must name the same model.
  // A saved training model gets a checked cleanup plan of its run: only an
  // administrator can delete it, and the answer has run_id and plan_id. All
  // other deletions are jobs of the model library.
  ServiceResult Delete(const AuthCredentials& caller, const std::string& model_id,
                       const std::string& path) const;

 private:
  ServiceResult DeletePath(const AuthCredentials& caller, const std::string& path) const;
  ServiceResult DeleteTrained(const AuthCredentials& caller, const std::string& run_id,
                              const std::string& sha256) const;
  // The receipt of a cleanup plan of this run and person that is not finished.
  // A plan that failed, was stopped or has no work for the nodes yet starts
  // again. Empty: there is no plan.
  static nlohmann::json ResumeCleanup(TrainingArtifactCleanup& cleanup, const std::string& plan_id,
                                      const std::string& run_id, int actor,
                                      const std::string& key);

  const ModelLibraryService& library_;
  std::string db_path_;
};

}  // namespace naim::controller
