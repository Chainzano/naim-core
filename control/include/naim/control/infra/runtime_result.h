#pragma once

#include <variant>

#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The result of a request to a runtime of a plane: the answer of the runtime,
// or a result of the controller when the runtime did not answer.
class RuntimeResult final {
 public:
  static RuntimeResult Answer(HttpResponse answer);
  static RuntimeResult Local(ServiceResult result, bool definitely_not_sent = false);

  // The result of the controller, or nullptr when the runtime answered.
  const ServiceResult* local() const;
  // The result as an answer for a client in the controller. A result of the
  // controller has the status code of its outcome and its payload as the body.
  HttpResponse AsAnswer() const;
  int status_code() const;
  bool OutcomeKnown() const { return local() == nullptr || definitely_not_sent_; }

 private:
  explicit RuntimeResult(std::variant<HttpResponse, ServiceResult> value);

  std::variant<HttpResponse, ServiceResult> value_;
  bool definitely_not_sent_ = false;
};

}  // namespace naim::controller
