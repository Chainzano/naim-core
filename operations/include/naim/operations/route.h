#pragma once

#include <string>
#include <vector>

#include "naim/operations/exempt_route.h"
#include "naim/operations/operation.h"

namespace naim::operations {

// One method and path of the HTTP API. It belongs to operations or it is an
// exempt route.
struct Route {
  std::string method;
  std::string path;
  // More than one operation can read the same data.
  std::vector<const Operation*> operations = {};
  // nullptr: the route has operations.
  const ExemptRoute* exempt = nullptr;
};

}  // namespace naim::operations
