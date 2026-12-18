#include "naim/api/training/training_http_access.h"

namespace naim::controller {

TrainingAccess::Need TrainingHttpAccess::Need(const HttpRequest& request) {
  return request.method == "GET" || request.method == "HEAD"
             ? TrainingAccess::Need::Read
             : TrainingAccess::Need::TrainingChange;
}

}  // namespace naim::controller
