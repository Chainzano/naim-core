#include "naim/api/delegation/controller_connector_service.h"

namespace naim::controller {

ControllerConnectorService::ControllerConnectorService(
    std::string database, const SignInSettings &sign_in, const TelemetryLiveStore &telemetry)
    : tasks_(std::move(database), sign_in, telemetry) {}

void ControllerConnectorService::SetLocalRequest(
    TaskDelegationHttp::LocalRequest request) {
  tasks_.SetLocalRequest(std::move(request));
}

std::optional<HttpResponse>
ControllerConnectorService::HandleRequest(const RoutedRequest &request) {
  return tasks_.Handle(request);
}

} // namespace naim::controller
