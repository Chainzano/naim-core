#pragma once

#include <vector>

#include "naim/operations/exempt_route.h"

namespace naim::operations {

// All routes without an operation. To add a route here, give its reason.
class ExemptRoutes final {
 public:
  static const std::vector<ExemptRoute>& All();

 private:
  static std::vector<ExemptRoute> Collect();
};

}  // namespace naim::operations
