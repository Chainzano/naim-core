#include "naim/api/communication/communication_http_service.h"
#include "naim/api/delegation/controller_connector_service.h"

namespace naim::controller {
CommunicationHttpService::CommunicationHttpService(
    ControllerConnectorService &connector)
    : connector_(connector) {}

std::optional<HttpResponse>
CommunicationHttpService::HandleRequest(const std::string &,
                                        const RoutedRequest &request) const {
  return connector_.HandleRequest(request);
}
} // namespace naim::controller
