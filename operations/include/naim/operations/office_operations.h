#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The office of a plane.
class OfficeOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
