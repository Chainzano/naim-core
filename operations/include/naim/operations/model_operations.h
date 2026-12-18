#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The model library and its jobs.
class ModelOperations final {
 public:
  static std::vector<Operation> List();

 private:
  static std::vector<OperationField> JobIdFields();
};

}  // namespace naim::operations
