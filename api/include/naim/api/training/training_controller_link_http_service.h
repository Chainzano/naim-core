#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The administrator HTTP routes of /api/v1/training/controller-links: list,
// identity, approval, check and revoke. It calls
// TrainingControllerLinkService. The signed exchange route is
// TrainingControllerExchangeRouteHandler.
class TrainingControllerLinkHttpService final {
 public:
  static constexpr const char* kRoot = "/api/v1/training/controller-links";

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const HttpRequest& request) const;
};

}  // namespace naim::controller
