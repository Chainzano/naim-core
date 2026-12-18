#pragma once

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_outcome.h"

namespace naim::controller {

// The result of a control service operation: the outcome and the JSON
// payload for the caller.
struct ServiceResult {
  ServiceOutcome outcome = ServiceOutcome::Ok;
  nlohmann::json payload = nlohmann::json::object();
};

} // namespace naim::controller
