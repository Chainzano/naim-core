#pragma once

#include <string_view>
#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// All operations of the platform.
class OperationRegistry final {
 public:
  static const std::vector<Operation>& All();
  // nullptr: no operation has this name.
  static const Operation* Find(std::string_view name);

 private:
  static std::vector<Operation> Collect();
};

}  // namespace naim::operations
