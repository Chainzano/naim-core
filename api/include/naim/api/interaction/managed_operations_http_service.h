#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// This boundary derives identity from Controller authentication. No caller
// header or model field can supply the internal principal or authority.
class ManagedOperationsHttpService {
 public:
  static bool IsInvocation(const HttpRequest& request);
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        AuthSupportService& auth,
                                        const HttpRequest& request) const;
};

}  // namespace naim::controller
