#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Plane bundles.
class BundleOperations final {
 public:
  static std::vector<Operation> List();
};

}  // namespace naim::operations
