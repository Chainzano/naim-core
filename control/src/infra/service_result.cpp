#include "naim/control/infra/service_result.h"

namespace naim::controller {

ServiceResult ServiceResult::Refused(ServiceOutcome outcome, const std::string& status) {
  return ServiceResult{outcome, nlohmann::json{{"status", status}}};
}

ServiceResult ServiceResult::Refused(ServiceOutcome outcome, const std::string& status,
                                     const std::string& message) {
  return ServiceResult{outcome, nlohmann::json{{"status", status}, {"message", message}}};
}

}  // namespace naim::controller
