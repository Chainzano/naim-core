#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Administrator requests of /api/v1/training/controller-links: list, identity,
// approval, check and revoke. The signed exchange is in the API library.
class TrainingControllerLinkRequests final {
 public:
  static std::optional<HttpResponse> Handle(const std::string &database,
                                            const HttpRequest &request);
};

} // namespace naim::controller
