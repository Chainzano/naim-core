#pragma once

#include <string>

#include "naim/control/campus/campus_office_client.h"

namespace naim::controller {

// The offices of the planes of the controller database: requests go through
// PlaneOfficeService, the desired state comes from the controller store.
class CampusPlaneOfficeClient final : public ICampusOfficeClient {
 public:
  explicit CampusPlaneOfficeClient(std::string db_path);

  HttpResponse Post(const std::string& plane, const std::string& path_suffix,
                    const nlohmann::json& body) const override;
  nlohmann::json DesiredOffice(const std::string& plane) const override;

 private:
  std::string db_path_;
};

}  // namespace naim::controller
