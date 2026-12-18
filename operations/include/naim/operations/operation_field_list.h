#pragma once

#include <vector>

#include "naim/operations/operation_field.h"

namespace naim::operations {

// Fields that more than one operation has.
class OperationFieldList final {
 public:
  static std::vector<OperationField> Join(std::vector<OperationField> shared,
                                          std::vector<OperationField> own);
};

}  // namespace naim::operations
