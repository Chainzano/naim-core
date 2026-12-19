#include "naim/control/campus/campus_plane_office_client.h"

#include <utility>

#include "naim/control/office/plane_office_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

CampusPlaneOfficeClient::CampusPlaneOfficeClient(std::string db_path,
                                                 const ControllerNodeNames& nodes)
    : db_path_(std::move(db_path)), nodes_(nodes) {}

HttpResponse CampusPlaneOfficeClient::Post(const std::string& plane,
                                           const std::string& path_suffix,
                                           const json& body) const {
  PlaneOfficeRequest request;
  request.method = "POST";
  request.path_suffix = path_suffix;
  request.body = body.dump();
  return PlaneOfficeService(nodes_).Proxy(db_path_, plane, request).AsAnswer();
}

json CampusPlaneOfficeClient::DesiredOffice(const std::string& plane) const {
  naim::ControllerStore store(db_path_);
  store.Initialize();
  const auto state = store.LoadDesiredState(plane);
  if (!state.has_value() || state->office_json.empty()) {
    return nullptr;
  }
  return json::parse(state->office_json, nullptr, false);
}

}  // namespace naim::controller
