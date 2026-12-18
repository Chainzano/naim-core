#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The skills of a plane.
class PlaneSkillOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
