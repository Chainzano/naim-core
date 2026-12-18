#include "naim/operations/event_operations.h"

namespace naim::operations {

std::vector<Operation> EventOperations::List() {
  return {
      {.name = "events.list",
       .module = "events",
       .method = "GET",
       .path = "/api/v1/events",
       .description = "System events after a cursor."},
  };
}

}  // namespace naim::operations
