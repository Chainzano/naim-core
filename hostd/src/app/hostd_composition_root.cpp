#include "naim/host/app/hostd_composition_root.h"

#include <memory>

#include "naim/host/app/hostd_app_assignment_support.h"
#include "naim/host/app/hostd_app_controller_support.h"
#include "naim/host/app/hostd_app_observation_support.h"
#include "naim/host/app/hostd_service_component_factory.h"
#include "naim/host/app/hostd_support_component_factory.h"
#include "naim/host/backend/hostd_backend_factory.h"
#include "naim/host/cli/hostd_cli.h"
#include "naim/host/cli/hostd_command_line.h"
#include "naim/host/config/node_config_loader.h"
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
              settings_)),
      cli_(service_factory_->CreateCli(*assignment_service_, *observation_service_)),
      config_loader_(service_factory_->CreateConfigLoader()) {}

HostdCompositionRoot::~HostdCompositionRoot() = default;

int HostdCompositionRoot::Run(int argc, char** argv) const {
  const HostdCommandLine command_line(argc, argv);
  return cli_->Run(command_line, *config_loader_, argv[0]);
}

}  // namespace naim::hostd
