#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The Skills Factory.
class SkillOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
