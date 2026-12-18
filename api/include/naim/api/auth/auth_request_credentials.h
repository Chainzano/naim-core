#pragma once

#include "naim/control/auth/auth_credentials.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the credentials of an HTTP request for AuthSupportService.
class AuthRequestCredentials final {
 public:
  static AuthCredentials From(const HttpRequest& request);
};

}  // namespace naim::controller
