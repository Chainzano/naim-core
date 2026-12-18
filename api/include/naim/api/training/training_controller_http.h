#pragma once
#include "naim/api/http/controller_http_route_handler.h"

namespace naim::controller {
class TrainingControllerExchangeRouteHandler final
    : public IControllerHttpRouteHandler {
public:
  std::optional<HttpResponse>
  TryHandle(const std::string &database, const std::string &artifacts,
            const HttpRequest &request) const override;
};
} // namespace naim::controller
