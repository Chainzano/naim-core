#pragma once

#include <string>

#include "naim/api/scheduler/scheduler_http_service.h"
#include "naim/api/server/controller_core_services.h"
#include "naim/control/read_model/read_model_cli_service.h"
#include "naim/control/scheduler/scheduler_execution_support.h"

namespace naim::controller {

class ControllerSchedulerServiceFactory final : public ISchedulerServiceFactory {
 public:
  explicit ControllerSchedulerServiceFactory(const ControllerCoreServices& core);

  SchedulerService CreateSchedulerService(const std::string& db_path,
                                          const std::string& artifacts_root) const override;

 private:
  const ControllerCoreServices& core_;
  const ReadModelCliService read_model_cli_;
  const SchedulerExecutionSupport execution_;
};

}  // namespace naim::controller
