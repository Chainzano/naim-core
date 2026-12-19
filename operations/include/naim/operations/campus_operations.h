#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The offices of all planes together.
class CampusOperations final {
 public:
  static std::vector<Operation> List();

 private:
  // The entries of the inbox that a call changes.
  static OperationField Items();
};

}  // namespace naim::operations
