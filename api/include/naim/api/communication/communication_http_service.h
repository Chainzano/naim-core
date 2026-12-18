#pragma once

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {
class ControllerConnectorService;

class CommunicationHttpService final {
public:
  explicit CommunicationHttpService(ControllerConnectorService &connector);
  std::optional<HttpResponse> HandleRequest(const std::string &database,
                                            const HttpRequest &request) const;

private:
  ControllerConnectorService &connector_;
};
} // namespace naim::controller
