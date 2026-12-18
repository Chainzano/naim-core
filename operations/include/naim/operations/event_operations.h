#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// System events.
class EventOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
