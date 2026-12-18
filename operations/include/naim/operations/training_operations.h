#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Training drafts, runs, results, budgets and node storage.
class TrainingOperations final {
 public:
  static std::vector<Operation> List();

 private:
  static std::vector<OperationField> DraftFields();
  static std::vector<OperationField> PlanIdFields();
};

}  // namespace naim::operations
