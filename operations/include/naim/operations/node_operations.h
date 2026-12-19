#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Nodes, their state and their assignments.
class NodeOperations final {
 public:
  static std::vector<Operation> List();

 private:
  // The reason of a change.
  static OperationField Message();
};

}  // namespace naim::operations
