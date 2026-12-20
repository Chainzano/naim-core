#include "naim/host/app/hostd_service_component_factory.h"

#include "naim/host/backend/hostd_backend_factory.h"
#include "naim/host/observation/hostd_observation_service.h"
#include "naim/host/state_apply/hostd_assignment_service.h"

namespace naim::hostd {

std::unique_ptr<HostdBackendFactory> HostdServiceComponentFactory::CreateBackendFactory(
    const IHttpHostdBackendSupport& support) const {
  return std::make_unique<HostdBackendFactory>(support);
}

std::unique_ptr<HostdObservationService> HostdServiceComponentFactory::CreateObservationService(
    const IHostdBackendFactory& backend_factory,
    const IHostdObservationSupport& support) const {
  return std::make_unique<HostdObservationService>(backend_factory, support);
}

std::unique_ptr<HostdAssignmentService> HostdServiceComponentFactory::CreateAssignmentService(
    const IHostdBackendFactory& backend_factory,
    const IHostdAssignmentSupport& support,
    const HostdObservationService& observation_service,
    const NodeAgentSettings& settings) const {
  return std::make_unique<HostdAssignmentService>(
      backend_factory, support, observation_service, settings);
}

}  // namespace naim::hostd
