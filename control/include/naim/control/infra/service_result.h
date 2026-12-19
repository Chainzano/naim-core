#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_outcome.h"

namespace naim::controller {

// The result of a control service operation: the outcome and the JSON
// payload for the caller.
struct ServiceResult {
  ServiceOutcome outcome = ServiceOutcome::Ok;
  nlohmann::json payload = nlohmann::json::object();

  // A refusal says its reason in "status" and, for a person, in "message".
  static ServiceResult Refused(ServiceOutcome outcome, const std::string& status);
  static ServiceResult Refused(ServiceOutcome outcome, const std::string& status,
                               const std::string& message);
};

} // namespace naim::controller
