#pragma once

#include <map>
#include <string>

#include "naim/control/office/office_transport.h"
#include "naim/control/settings/controller_node_names.h"

namespace naim::controller {

// The office of a plane through PlaneOfficeService.
class PlaneOfficeTransport final : public OfficeTransport {
 public:
  PlaneOfficeTransport(std::string db_path, std::string plane_name,
                       const ControllerNodeNames& nodes);
  HttpResponse Send(const std::string& method,
                    const std::string& suffix,
                    const std::map<std::string, std::string>& query,
                    const std::string& body) override;

 private:
  std::string db_path_;
  std::string plane_name_;
  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller
