#include "naim/api/delegation/controller_connector_service.h"

namespace naim::controller {

ControllerConnectorService::ControllerConnectorService(std::string database)
    : tasks_(std::move(database)) {}

void ControllerConnectorService::SetLocalRequest(
    TaskDelegationHttp::LocalRequest request) {
  tasks_.SetLocalRequest(std::move(request));
}

std::optional<HttpResponse>
ControllerConnectorService::HandleRequest(const RoutedRequest &request) {
  return tasks_.Handle(request);
}

} // namespace naim::controller
