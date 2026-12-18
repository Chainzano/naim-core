#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Managed storage.
class StorageOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
