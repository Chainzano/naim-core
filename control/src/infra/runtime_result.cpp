#include "naim/control/infra/runtime_result.h"

#include <utility>

#include "naim/control/infra/service_outcome_code.h"

namespace naim::controller {

RuntimeResult::RuntimeResult(std::variant<HttpResponse, ServiceResult> value)
    : value_(std::move(value)) {}

RuntimeResult RuntimeResult::Answer(HttpResponse answer) {
  return RuntimeResult(std::move(answer));
}

RuntimeResult RuntimeResult::Local(ServiceResult result, bool definitely_not_sent) {
  RuntimeResult local(std::move(result));
  local.definitely_not_sent_ = definitely_not_sent;
  return local;
}

const ServiceResult* RuntimeResult::local() const { return std::get_if<ServiceResult>(&value_); }

int RuntimeResult::status_code() const {
  if (const auto* answer = std::get_if<HttpResponse>(&value_)) return answer->status_code;
  return ServiceOutcomeCode::Of(std::get<ServiceResult>(value_).outcome);
}

HttpResponse RuntimeResult::AsAnswer() const {
  if (const auto* answer = std::get_if<HttpResponse>(&value_)) {
    return *answer;
  }
  const auto& result = std::get<ServiceResult>(value_);
  HttpResponse answer;
  answer.status_code = ServiceOutcomeCode::Of(result.outcome);
  answer.content_type = "application/json";
  answer.headers["Content-Type"] = answer.content_type;
  answer.body = result.payload.dump();
  return answer;
}

}  // namespace naim::controller
