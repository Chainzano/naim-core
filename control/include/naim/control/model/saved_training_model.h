#pragma once

#include <string>

namespace naim::controller {

// One copy of a model that training saved.
struct SavedTrainingModel {
  std::string sha256;
  std::string name;
  // The run that saved it. Empty: no run has it, for example after a reset of
  // the training data.
  std::string run_id = {};
  std::string path;
  // The artifact records have this copy, so a checked cleanup can delete it.
  bool recorded = false;
  // The cleanup plan that started to delete this copy. Empty: no plan.
  std::string cleanup_id = {};
};

}  // namespace naim::controller
