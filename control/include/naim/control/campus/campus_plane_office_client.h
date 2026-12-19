#pragma once

#include <string>

#include "naim/control/campus/campus_office_client.h"
#include "naim/control/settings/controller_node_names.h"

namespace naim::controller {

// The offices of the planes of the controller database: requests go through
// PlaneOfficeService, the desired state comes from the controller store.
class CampusPlaneOfficeClient final : public ICampusOfficeClient {
 public:
  CampusPlaneOfficeClient(std::string db_path, const ControllerNodeNames& nodes);

  HttpResponse Post(const std::string& plane, const std::string& path_suffix,
                    const nlohmann::json& body) const override;
  nlohmann::json DesiredOffice(const std::string& plane) const override;

 private:
  std::string db_path_;
  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller
