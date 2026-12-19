#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Training drafts, runs, results, budgets and node storage.
class TrainingOperations final {
 public:
  static std::vector<Operation> List();

 private:
  static std::vector<OperationField> DraftFields(bool needs_name_and_budget);
  static std::vector<OperationField> ExecutorFields();
  static std::vector<OperationField> JobFields();
  static std::vector<OperationField> PlanIdFields();
};

}  // namespace naim::operations
