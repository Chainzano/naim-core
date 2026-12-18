#pragma once

#include <map>
#include <string>

#include "naim/control/office/office_transport.h"

namespace naim::controller {

// The office of a plane through PlaneOfficeService.
class PlaneOfficeTransport final : public OfficeTransport {
 public:
  PlaneOfficeTransport(std::string db_path, std::string plane_name);
  HttpResponse Send(const std::string& method,
                    const std::string& suffix,
                    const std::map<std::string, std::string>& query,
                    const std::string& body) override;

 private:
  std::string db_path_;
  std::string plane_name_;
};

}  // namespace naim::controller
