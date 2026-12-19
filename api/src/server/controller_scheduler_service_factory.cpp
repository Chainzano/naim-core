#include "naim/api/server/controller_scheduler_service_factory.h"

#include <memory>

#include "naim/control/scheduler/scheduler_execution_dependencies.h"

namespace naim::controller {

ControllerSchedulerServiceFactory::ControllerSchedulerServiceFactory(
    const ControllerCoreServices& core)
    : core_(core),
      read_model_cli_(core.print, core.aggregates, core.scheduler_view, core.settings.telemetry,
                      core.defaults.DefaultStaleAfterSeconds(),
                      core.defaults.VerificationStableSamplesRequired()),
      execution_(std::make_shared<ControllerSchedulerAssignmentQuerySupport>(
                     core.realization, core.defaults.DefaultArtifactsRoot()),
                 std::make_shared<ControllerSchedulerVerificationSupport>(core.runtime_support),
                 SchedulerExecutionVerificationConfig{
                     core.defaults.VerificationTimeoutSeconds(),
                     core.defaults.VerificationStableSamplesRequired(),
                 }) {}

SchedulerService ControllerSchedulerServiceFactory::CreateSchedulerService(
    const std::string& db_path, const std::string& artifacts_root) const {
  return SchedulerService(db_path, artifacts_root, core_.defaults.DefaultStaleAfterSeconds(),
                          core_.defaults.VerificationStableSamplesRequired(), core_.aggregates,
                          core_.scheduler_view, read_model_cli_, core_.print,
                          core_.runtime_support, execution_, core_.realization, core_.events);
}

}  // namespace naim::controller
