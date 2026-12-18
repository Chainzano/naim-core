#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class MaglevDeviceHttpService {
 public:
  explicit MaglevDeviceHttpService(AuthSupportService& auth_support);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const HttpRequest& request) const;

 private:
  AuthSupportService& auth_support_;
};

}  // namespace naim::controller
