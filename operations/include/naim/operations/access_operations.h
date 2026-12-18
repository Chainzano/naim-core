#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Users, sessions, invites and sign-in keys.
class AccessOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
