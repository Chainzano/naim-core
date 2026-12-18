#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The plane registry and its lifecycle.
class PlaneOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
