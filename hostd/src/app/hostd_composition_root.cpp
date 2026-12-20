#include "naim/host/app/hostd_composition_root.h"

#include <memory>

#include "naim/host/app/hostd_app_assignment_support.h"
#include "naim/host/app/hostd_app_controller_support.h"
#include "naim/host/app/hostd_app_observation_support.h"
#include "naim/host/app/hostd_service_component_factory.h"
#include "naim/host/app/hostd_support_component_factory.h"
#include "naim/host/backend/hostd_backend_factory.h"
#include "naim/host/observation/hostd_observation_service.h"
#include "naim/host/state_apply/hostd_assignment_service.h"

namespace naim::hostd {

HostdCompositionRoot::HostdCompositionRoot(const std::string_view program)
    : settings_(NodeAgentSettings::Load(Environment::OfProcess())),
      support_factory_(std::make_unique<HostdSupportComponentFactory>()),
      service_factory_(std::make_unique<HostdServiceComponentFactory>()),
      backend_support_(support_factory_->CreateBackendSupport(program)),
      backend_factory_(service_factory_->CreateBackendFactory(*backend_support_)),
      observation_support_(support_factory_->CreateObservationSupport()),
      observation_service_(
          service_factory_->CreateObservationService(*backend_factory_, *observation_support_)),
      assignment_support_(support_factory_->CreateAssignmentSupport(program, settings_)),
      assignment_service_(
          service_factory_->CreateAssignmentService(
              *backend_factory_,
              *assignment_support_,
              *observation_service_,
              settings_)) {}

HostdCompositionRoot::~HostdCompositionRoot() = default;

}  // namespace naim::hostd
