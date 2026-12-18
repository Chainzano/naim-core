#pragma once

namespace naim::controller {

// The outcome of a control service operation. Naim::Api gives each outcome
// its HTTP status code (ServiceResultResponse).
enum class ServiceOutcome {
  Ok,
  Accepted,
  InvalidRequest,
  NotFound,
  Conflict,
  UpstreamFailure,
};

} // namespace naim::controller
