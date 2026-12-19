#include "naim/control/infra/service_outcome_code.h"

namespace naim::controller {

int ServiceOutcomeCode::Of(ServiceOutcome outcome) {
  switch (outcome) {
  case ServiceOutcome::Ok:
    return 200;
  case ServiceOutcome::Created:
    return 201;
  case ServiceOutcome::Accepted:
    return 202;
  case ServiceOutcome::InvalidRequest:
    return 400;
  case ServiceOutcome::Unauthorized:
    return 401;
  case ServiceOutcome::Forbidden:
    return 403;
  case ServiceOutcome::NotFound:
    return 404;
  case ServiceOutcome::MethodNotAllowed:
    return 405;
  case ServiceOutcome::Conflict:
    return 409;
  case ServiceOutcome::Gone:
    return 410;
  case ServiceOutcome::Unprocessable:
    return 422;
  case ServiceOutcome::InternalError:
    return 500;
  case ServiceOutcome::UpstreamFailure:
    return 502;
  case ServiceOutcome::Unavailable:
    return 503;
  case ServiceOutcome::UpstreamTimeout:
    return 504;
  }
  return 500;
}

} // namespace naim::controller
