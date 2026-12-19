#pragma once

#include <memory>
#include <string>

#include "naim/install/app/hostd_registration_service.h"
#include "naim/launcher/launcher_doctor_service.h"
#include "naim/install/config/generated_config_loader.h"
#include "naim/install/config/install_layout.h"
#include "naim/install/install/launcher_install_service.h"
#include "naim/install/platform/launcher_path_resolver.h"
#include "naim/install/platform/process_runner.h"
#include "naim/install/platform/signal_manager.h"
#include "naim/install/run/launcher_run_service.h"
#include "naim/launcher/launcher_command_line.h"

namespace naim::launcher {

class LauncherCompositionRoot {
 public:
  LauncherCompositionRoot();

  int Run(const LauncherCommandLine& command_line, const char* argv0) const;

 private:
  void RunServiceCommand(const std::string& action,
                         const std::string& role,
                         const ServiceOptions& options) const;

  std::unique_ptr<SignalManager> signal_manager_;
  std::unique_ptr<LauncherPathResolver> path_resolver_;
  std::unique_ptr<ProcessRunner> process_runner_;
  std::unique_ptr<InstallLayoutResolver> install_layout_resolver_;
  std::unique_ptr<GeneratedConfigLoader> config_loader_;
  std::unique_ptr<LauncherInstallService> install_service_;
  std::unique_ptr<LauncherRunService> run_service_;
  std::unique_ptr<LauncherDoctorService> doctor_service_;
  std::unique_ptr<HostdRegistrationService> hostd_registration_service_;
};

}  // namespace naim::launcher
