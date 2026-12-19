#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/model/model_library_service.h"

namespace naim::controller {

// Deletes a model of the library by its id or by its path.
class ModelEntryDeletion final {
 public:
  ModelEntryDeletion(const ModelLibraryService& library, std::string db_path);

  // One of `model_id` and `path` can be empty. Both must name the same model.
  // A saved training model that `model_id` names gets a checked cleanup plan of
  // its run: only an administrator can delete it, and the answer has run_id and
  // plan_id. All other deletions are jobs of the model library.
  ServiceResult Delete(const AuthCredentials& caller, const std::string& model_id,
                       const std::string& path) const;

 private:
  ServiceResult DeleteTrained(const AuthCredentials& caller, const nlohmann::json& model) const;

  const ModelLibraryService& library_;
  std::string db_path_;
};

}  // namespace naim::controller
