#pragma once

#include <string>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The job of a node assignment, for example a model download or a training run.
class HostAssignmentJob final {
 public:
  // The ID in the payload of the assignment. Empty when it has no job.
  static std::string Id(const naim::HostAssignment& assignment);
};

}  // namespace naim::controller
