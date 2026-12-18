#pragma once

#include <memory>
#include <optional>
#include <string>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/bundle/bundle_cli_service_interface.h"
#include "naim/control/host/host_registry_service_interface.h"
#include "naim/control/plane/plane_service_interface.h"
#include "naim/control/read_model/read_model_cli_service_interface.h"
#include "naim/control/scheduler/assignment_orchestration_service_interface.h"
#include "naim/control/scheduler/scheduler_service_interface.h"
#include "naim/control/web/web_ui_service_interface.h"
#include "naim/controller/app/controller_cli.h"
#include "naim/controller/app/controller_command_line.h"
#include "naim/controller/app/controller_serve_service_interface.h"
#include "naim/controller/app/remote_controller_cli_service_interface.h"

namespace naim::controller {

class ControllerComponentFactory;

class ControllerCompositionRoot final : public IControllerServeService {
 public:
  ControllerCompositionRoot(std::string db_path, std::string artifacts_root);
  ~ControllerCompositionRoot();

  ControllerCompositionRoot(const ControllerCompositionRoot&) = delete;
  ControllerCompositionRoot& operator=(const ControllerCompositionRoot&) = delete;

  int Serve(const std::string &listen_host, int listen_port,
            const std::optional<std::string> &requested_ui_root,
            const std::optional<std::string> &skills_factory_upstream,
            const std::optional<std::string> &internal_listen_host) override;
  int ServeSkillsFactory(
      const std::string& listen_host,
      int listen_port) override;

 ControllerCli BuildCli(const ControllerCommandLine& cli);

 private:
  std::unique_ptr<ControllerComponentFactory> factory_;
  std::string db_path_;
  std::string artifacts_root_;
  std::unique_ptr<AuthSupportService> auth_support_;
  std::unique_ptr<IBundleCliService> bundle_cli_service_;
  std::unique_ptr<IReadModelCliService> read_model_cli_service_;
  std::unique_ptr<IHostRegistryService> host_registry_service_;
  std::unique_ptr<IPlaneService> plane_service_;
  std::unique_ptr<IAssignmentOrchestrationService> assignment_orchestration_service_;
  std::unique_ptr<ISchedulerService> scheduler_service_;
  std::unique_ptr<IWebUiService> web_ui_service_;
};

}  // namespace naim::controller
