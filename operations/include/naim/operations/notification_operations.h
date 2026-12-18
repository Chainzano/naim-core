#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Email notifications of a user.
class NotificationOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
