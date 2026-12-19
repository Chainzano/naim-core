#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/model/saved_training_model.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// All copies of the saved training models, also those that the catalog of the
// model library does not show: the copies on other nodes, the models of hidden
// runs and the models that stay after a reset of the training data.
class SavedTrainingModels final {
 public:
  explicit SavedTrainingModels(naim::ControllerStore& store);

  // The copy at this path that a checked cleanup can delete.
  std::optional<SavedTrainingModel> FindRecorded(const std::string& path) const;
  std::vector<SavedTrainingModel> CopiesOf(const std::string& sha256) const;
  // A copy that is, holds or is in one of the paths.
  std::optional<SavedTrainingModel> FindOverlap(const std::vector<std::string>& paths) const;

 private:
  void AddRuns(const naim::ControllerStore& store);
  void AddRetained(const naim::ControllerStore& store);
  void AddResult(const nlohmann::json& result, const std::string& run_id);
  // The path, and the path with the real name of its folder. The last part can
  // be a link: its deletion does not delete the model.
  static std::vector<std::string> Forms(const std::string& path);

  std::vector<SavedTrainingModel> copies_;
};

}  // namespace naim::controller
