#include "naim/host/app/hostd_support_component_factory.h"

#include "naim/host/app/hostd_app_assignment_support.h"
#include "naim/host/app/hostd_app_controller_support.h"
#include "naim/host/app/hostd_app_observation_support.h"

namespace naim::hostd {

std::unique_ptr<HostdAppControllerSupport> HostdSupportComponentFactory::CreateBackendSupport(
    const std::string_view program) const {
  return std::make_unique<HostdAppControllerSupport>(program);
}

std::unique_ptr<HostdAppObservationSupport> HostdSupportComponentFactory::CreateObservationSupport() const {
  return std::make_unique<HostdAppObservationSupport>();
}

std::unique_ptr<HostdAppAssignmentSupport> HostdSupportComponentFactory::CreateAssignmentSupport(
    const std::string_view program, const NodeAgentSettings& settings) const {
  return std::make_unique<HostdAppAssignmentSupport>(program, settings);
}

}  // namespace naim::hostd
