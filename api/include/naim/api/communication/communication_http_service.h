#pragma once

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {
class ControllerConnectorService;

class CommunicationHttpService final {
public:
  explicit CommunicationHttpService(ControllerConnectorService &connector);
  std::optional<HttpResponse> HandleRequest(const std::string &database,
                                            const RoutedRequest &request) const;

private:
  ControllerConnectorService &connector_;
};
} // namespace naim::controller
