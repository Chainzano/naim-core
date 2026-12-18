#include "naim/control/office/plane_office_transport.h"

#include <utility>

#include "naim/control/office/plane_office_service.h"

namespace naim::controller {

PlaneOfficeTransport::PlaneOfficeTransport(std::string db_path, std::string plane_name)
    : db_path_(std::move(db_path)), plane_name_(std::move(plane_name)) {}

HttpResponse PlaneOfficeTransport::Send(const std::string& method,
                                        const std::string& suffix,
                                        const std::map<std::string, std::string>& query,
                                        const std::string& body) {
  HttpRequest request;
  request.method = method;
  request.query_params = query;
  request.body = body;
  return PlaneOfficeService().Proxy(db_path_, plane_name_, request, suffix);
}

}  // namespace naim::controller
