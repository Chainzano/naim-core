#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The other services of a plane: agents, apps, browsing and voice.
class PlaneServiceOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
