#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Access keys, installation grants and MCP keys.
class KeyOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
