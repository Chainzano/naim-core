#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The Knowledge Vault.
class KnowledgeOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
