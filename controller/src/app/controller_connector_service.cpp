#include "app/controller_connector_service.h"

namespace naim::controller {

ControllerConnectorService::ControllerConnectorService(
    const std::string &database, const std::string &, const std::string &, int,
    int)
    : tasks_(database) {}

void ControllerConnectorService::SetLocalRequest(
    TaskDelegationHttp::LocalRequest request) {
  tasks_.SetLocalRequest(std::move(request));
}

std::optional<HttpResponse>
ControllerConnectorService::HandleRequest(const HttpRequest &request) {
  return tasks_.Handle(request);
}

} // namespace naim::controller
