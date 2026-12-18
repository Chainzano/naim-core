#include "naim/control/office/plane_office_result.h"

#include <utility>

#include "naim/control/infra/service_outcome_code.h"

namespace naim::controller {

PlaneOfficeResult::PlaneOfficeResult(std::variant<HttpResponse, ServiceResult> value)
    : value_(std::move(value)) {}

PlaneOfficeResult PlaneOfficeResult::Answer(HttpResponse answer) {
  return PlaneOfficeResult(std::move(answer));
}

PlaneOfficeResult PlaneOfficeResult::Refusal(ServiceOutcome outcome, const std::string& code,
                                             const std::string& message) {
  return PlaneOfficeResult(ServiceResult{
      outcome, nlohmann::json{{"status", "error"},
                              {"error", {{"code", code}, {"message", message}}},
                              {"message", message}}});
}

const ServiceResult* PlaneOfficeResult::refusal() const {
  return std::get_if<ServiceResult>(&value_);
}

HttpResponse PlaneOfficeResult::AsAnswer() const {
  if (const auto* answer = std::get_if<HttpResponse>(&value_)) {
    return *answer;
  }
  const auto& refused = std::get<ServiceResult>(value_);
  HttpResponse answer;
  answer.status_code = ServiceOutcomeCode::Of(refused.outcome);
  answer.content_type = "application/json";
  answer.body = refused.payload.dump();
  return answer;
}

}  // namespace naim::controller
