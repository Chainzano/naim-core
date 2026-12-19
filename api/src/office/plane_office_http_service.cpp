#include "naim/api/office/plane_office_http_service.h"

#include <string_view>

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
  auto response = result.AsAnswer();
  if (result.refusal() != nullptr) {
    response.headers["Content-Type"] = response.content_type;
  }
  return response;
}

std::string PlaneOfficeHttpService::PathSuffix(const RoutedRequest& request) {
  constexpr std::string_view kPlanes = "/api/v1/planes/";
  constexpr std::string_view kOffice = "/office";
  return request.http().path.substr(kPlanes.size() + request.Argument("id").size() +
                                    kOffice.size());
}

}  // namespace naim::controller
