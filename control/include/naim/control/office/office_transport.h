#pragma once

#include <map>
#include <string>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// Sends one request to the office service of a plane. The suffix is the part
// of the office path after /v1/office, for example /tasks.
class OfficeTransport {
 public:
  virtual ~OfficeTransport() = default;
  virtual HttpResponse Send(const std::string& method,
                            const std::string& suffix,
                            const std::map<std::string, std::string>& query,
                            const std::string& body) = 0;
};

}  // namespace naim::controller
