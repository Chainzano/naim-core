#pragma once

namespace naim::controller {

// The outcome of a control service operation. ServiceOutcomeCode gives the
// HTTP status code of each outcome to the handlers of Naim::Api.
enum class ServiceOutcome {
  Ok,
  Created,
  Accepted,
  InvalidRequest,
  Unauthorized,
  Forbidden,
  NotFound,
  MethodNotAllowed,
  Conflict,
  Unprocessable,
  InternalError,
  UpstreamFailure,
  Unavailable,
};

} // namespace naim::controller
