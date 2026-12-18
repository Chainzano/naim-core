#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Chat, sessions, program skills and subject memory of a plane.
class ChatOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
