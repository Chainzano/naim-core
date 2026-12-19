#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The devices of a Maglev user.
class MaglevOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
