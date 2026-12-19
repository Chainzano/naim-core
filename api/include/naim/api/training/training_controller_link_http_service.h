#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/control/auth/auth_credentials.h"
#include "naim/control/training/training_controller_link_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The administrator HTTP routes of /api/v1/training/controller-links: list,
// identity, approval, check and revoke. It calls
// TrainingControllerLinkService. The signed exchange route is
// TrainingControllerExchangeRouteHandler.
class TrainingControllerLinkHttpService final {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  // The length of the fingerprint that names a link.
  static constexpr std::size_t kFingerprintSize = 64;

  static HttpResponse Approve(const TrainingControllerLinkService& links,
                              const AuthCredentials& caller,
                              const RoutedRequest& request);
};

}  // namespace naim::controller
