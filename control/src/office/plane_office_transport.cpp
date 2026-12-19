#include "naim/control/office/plane_office_transport.h"

#include <utility>

#include "naim/control/office/plane_office_service.h"

namespace naim::controller {

PlaneOfficeTransport::PlaneOfficeTransport(std::string db_path, std::string plane_name,
                                           const ControllerNodeNames& nodes)
    : db_path_(std::move(db_path)), plane_name_(std::move(plane_name)), nodes_(nodes) {}

HttpResponse PlaneOfficeTransport::Send(const std::string& method,
                                        const std::string& suffix,
                                        const std::map<std::string, std::string>& query,
                                        const std::string& body) {
  PlaneOfficeRequest request;
  request.method = method;
  request.path_suffix = suffix;
  request.query = query;
  request.body = body;
  return PlaneOfficeService(nodes_).Proxy(db_path_, plane_name_, request).AsAnswer();
}

}  // namespace naim::controller
