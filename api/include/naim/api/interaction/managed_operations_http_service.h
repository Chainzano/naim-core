#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/api/settings/control_node_settings.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// This boundary derives identity from Controller authentication. No caller
// header or model field can supply the internal principal or authority.
class ManagedOperationsHttpService {
 public:
  explicit ManagedOperationsHttpService(const ManagedOperationsSettings& settings)
      : settings_(settings) {}

  static bool IsInvocation(const RoutedRequest& request);
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        AuthSupportService& auth,
                                        const RoutedRequest& request) const;

 private:
  static bool HasRoute(const RoutedRequest& request);

  const ManagedOperationsSettings& settings_;
};

}  // namespace naim::controller
