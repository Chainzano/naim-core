#include "naim/api/server/controller_core_services.h"

#include <memory>

#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/scheduler/scheduler_domain_support.h"

namespace naim::controller {

ControllerCoreServices::ControllerCoreServices(const ControlSettings& control_settings,
                                               const TelemetryLiveStore* telemetry)
    : settings(control_settings),
      defaults{},
      request_support{},
      runtime_support{},
      events{},
      desired_state_policy(telemetry),
      realization(&runtime_support, defaults.DefaultStaleAfterSeconds(), settings.compose),
      print(runtime_support),
      bundles(print, desired_state_policy, realization, settings, runtime_support,
              defaults.DefaultArtifactsRoot(), defaults.DefaultStaleAfterSeconds()),
      read_model(runtime_support),
      scheduler_view{},
      scheduler_domain(
          std::make_shared<ControllerSchedulerDomainSupport>(runtime_support, realization),
          SchedulerDomainPolicyConfig{
              defaults.DefaultStaleAfterSeconds(),
              defaults.MinimumSafeDirectRebalanceScore(),
              defaults.WorkerMinimumResidencySeconds(),
              defaults.NodeCooldownAfterMoveSeconds(),
              85,
              1024,
          }),
      aggregates(scheduler_domain, scheduler_view,
                 defaults.MaximumRebalanceIterationsPerGeneration()),
      assignments(events, print, defaults.DefaultArtifactsRoot()) {}

PlaneService ControllerCoreServices::MakePlaneService(const std::string& db_path) const {
  return PlaneService(
      db_path,
      std::make_shared<ControllerPlaneLifecycleSupport>(desired_state_policy, realization,
                                                        defaults.DefaultArtifactsRoot()),
      settings);
}

}  // namespace naim::controller
