#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The Knowledge Vault.
class KnowledgeOperations final {
 public:
  static std::vector<Operation> List();

 private:
  static std::vector<OperationField> ScopeFields();
  static std::vector<OperationField> GraphFields();
};

}  // namespace naim::operations
