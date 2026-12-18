#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The offices of the planes as the campus actions use them.
class ICampusOfficeClient {
 public:
  virtual ~ICampusOfficeClient() = default;

  // A POST to the office of `plane`: the path after /office and the JSON body.
  virtual HttpResponse Post(const std::string& plane, const std::string& path_suffix,
                            const nlohmann::json& body) const = 0;
  // The office section of the desired state of `plane`, or null.
  virtual nlohmann::json DesiredOffice(const std::string& plane) const = 0;
};

}  // namespace naim::controller
