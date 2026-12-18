#pragma once

#include "naim/control/auth/auth_credentials.h"
#include "naim/http/controller_http_types.h"

// Reads the credentials of an HTTP request for AuthSupportService.
class AuthRequestCredentials final {
 public:
  static naim::controller::AuthCredentials From(const HttpRequest& request);
};
