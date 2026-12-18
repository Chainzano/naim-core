#include "naim/api/office/plane_office_http_service.h"

#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/office/plane_office_service.h"

namespace naim::controller {

HttpResponse PlaneOfficeHttpService::Handle(const std::string& db_path,
                                            const std::string& plane_name,
                                            const HttpRequest& request,
                                            const std::string& path_suffix,
                                            const std::string& decided_by) {
  PlaneOfficeRequest office_request;
  office_request.method = request.method;
  office_request.path_suffix = path_suffix;
  office_request.query = request.query_params;
  office_request.body = request.body;
  office_request.decided_by = decided_by;
  const auto result = PlaneOfficeService().Proxy(db_path, plane_name, office_request);
  const auto* refusal = result.refusal();
  if (refusal == nullptr) {
    return result.AsAnswer();
  }
  HttpResponse response;
  response.status_code = ServiceOutcomeCode::Of(refusal->outcome);
  response.content_type = "application/json";
  response.headers["Content-Type"] = response.content_type;
  response.body = refusal->payload.dump();
  return response;
}

}  // namespace naim::controller
