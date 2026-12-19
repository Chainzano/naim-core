#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

class IControllerHttpRouteHandler {
 public:
  virtual ~IControllerHttpRouteHandler() = default;

  virtual std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const = 0;
};

}  // namespace naim::controller
