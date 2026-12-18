#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Placement and rollout actions.
class SchedulerOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
