#pragma once

#include "naim/control/training/training_access.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The Training access that the method of a request needs.
class TrainingHttpAccess final {
 public:
  static TrainingAccess::Need Need(const HttpRequest& request);
};

}  // namespace naim::controller
