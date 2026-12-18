#pragma once

#include "naim/control/auth/auth_credentials.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the credentials of a training request for AuthSupportService. It is
// the same as AuthRequestCredentials in Naim::Api. The training handlers read
// HTTP requests until their route dispatch moves to Naim::Api. Remove this
// class then.
class TrainingRequestCredentials final {
 public:
  static AuthCredentials From(const HttpRequest& request);
};

}  // namespace naim::controller
