#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Tasks that another plane or controller does.
class DelegationOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
