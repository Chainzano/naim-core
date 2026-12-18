#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Health, nodes and the summary of the control node.
class SystemOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
