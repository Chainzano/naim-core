#pragma once

#include <string>

#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The JSON responses of the Training HTTP routes.
class TrainingHttpReply final {
 public:
  // The response of an operation result.
  static HttpResponse Of(const ServiceResult& result);
  // A response with only a message, for a route or transport error.
  static HttpResponse Message(int status_code, const std::string& message);
};

}  // namespace naim::controller
