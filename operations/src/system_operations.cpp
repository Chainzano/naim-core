#include "naim/operations/system_operations.h"

namespace naim::operations {

std::vector<Operation> SystemOperations::List() {
  return {
      {.name = "system.status",
       .module = "system",
       .method = "GET",
       .path = "/api/v1/health",
       .description = "Controller health and component status."},
      {.name = "system.nodes",
       .module = "system",
       .method = "GET",
       .path = "/api/v1/hostd/hosts",
       .description = "Registered nodes and observed resources."},
      {.name = "system.dashboard",
       .module = "system",
       .method = "GET",
       .path = "/api/v1/dashboard",
       .description = "System summary."},
  };
}

}  // namespace naim::operations
