#pragma once

#include <string>
#include <variant>

#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The result of an office request: the answer of the office, or the refusal
// of the controller when the request did not get an answer.
class PlaneOfficeResult final {
 public:
  static PlaneOfficeResult Answer(HttpResponse answer);
  static PlaneOfficeResult Refusal(ServiceOutcome outcome, const std::string& code,
                                   const std::string& message);

  // The refusal of the controller, or nullptr when the office answered.
  const ServiceResult* refusal() const;
  // The result as an answer for a client in the controller. A refusal has
  // the status code of its outcome and its payload as the body.
  HttpResponse AsAnswer() const;

 private:
  explicit PlaneOfficeResult(std::variant<HttpResponse, ServiceResult> value);

  std::variant<HttpResponse, ServiceResult> value_;
};

}  // namespace naim::controller
