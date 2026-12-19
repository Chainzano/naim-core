#pragma once

#include <map>
#include <string>

#include "naim/operations/route.h"

namespace naim::operations {

// The route of a request and the arguments from its path.
struct RouteMatch {
  const Route* route = nullptr;
  // For example {"id": "maglev"}. The argument "path" is the rest of the path
  // below a forwarded prefix. It starts with "/" or it is empty.
  std::map<std::string, std::string> arguments = {};
};

}  // namespace naim::operations
