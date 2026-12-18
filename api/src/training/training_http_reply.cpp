#include "naim/api/training/training_http_reply.h"

#include "naim/control/infra/service_outcome_code.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

HttpResponse TrainingHttpReply::Of(const ServiceResult& result) {
  return HttpMessageSupport::BuildJsonResponse(ServiceOutcomeCode::Of(result.outcome),
                                               result.payload);
}

HttpResponse TrainingHttpReply::Message(int status_code, const std::string& message) {
  return HttpMessageSupport::BuildJsonResponse(status_code, {{"message", message}});
}

HttpResponse TrainingHttpReply::Payload(int status_code, const nlohmann::json& payload) {
  return HttpMessageSupport::BuildJsonResponse(status_code, payload);
}

}  // namespace naim::controller
