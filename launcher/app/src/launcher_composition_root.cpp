#include "naim/launcher/launcher_composition_root.h"

#include <iostream>
#include <optional>
#include <stdexcept>
#include <vector>

#include "naim/install/install/install_result_text.h"
#include "naim/launcher/launcher_install_options_reader.h"
#include "naim/launcher/launcher_run_options_reader.h"

namespace naim::launcher {

LauncherCompositionRoot::LauncherCompositionRoot()
    : signal_manager_(std::make_unique<SignalManager>()),
      path_resolver_(std::make_unique<LauncherPathResolver>()),
      process_runner_(std::make_unique<ProcessRunner>()),
      install_layout_resolver_(std::make_unique<InstallLayoutResolver>()),
      config_loader_(std::make_unique<GeneratedConfigLoader>(*install_layout_resolver_)),
      install_service_(
          std::make_unique<LauncherInstallService>(*install_layout_resolver_, *process_runner_)),
      run_service_(std::make_unique<LauncherRunService>(
          *process_runner_,
          *install_service_)),
      doctor_service_(std::make_unique<LauncherDoctorService>(*process_runner_)),
      hostd_registration_service_(std::make_unique<HostdRegistrationService>()) {}

int LauncherCompositionRoot::Run(
    const LauncherCommandLine& command_line,
    const char* argv0) const {
  signal_manager_->RegisterHandlers();

  if (!command_line.HasCommand()) {
    command_line.PrintUsage(std::cout);
    return 1;
  }

  const std::filesystem::path self_path = path_resolver_->ResolveSelfPath(argv0);
  const std::vector<std::string>& args = command_line.args();
  const std::string& command = command_line.command();

  try {
    if (command == "version") {
      std::cout << "naim-node 0.1.0\n";
      return 0;
    }

    if (command == "doctor") {
      doctor_service_->Run(
          self_path,
          args.size() > 1 ? std::optional<std::string>(args[1]) : std::nullopt);
      return 0;
    }

    if (command == "connect-hostd") {
      const auto db_path = command_line.FindFlagValue("--db");
      const auto node_name = command_line.FindFlagValue("--node");
      const auto public_key = command_line.FindFlagValue("--public-key");
      if (!db_path || !node_name || !public_key) {
        throw std::runtime_error("--db, --node and --public-key are required for connect-hostd");
      }
      hostd_registration_service_->Connect({
          .db_path = *db_path,
          .node_name = *node_name,
          .public_key = *public_key,
          .advertised_address = command_line.FindFlagValue("--address").value_or(""),
          .controller_fingerprint =
              command_line.FindFlagValue("--controller-fingerprint").value_or(""),
          .transport_mode = command_line.FindFlagValue("--transport").value_or("out"),
          .execution_mode = command_line.FindFlagValue("--execution-mode").value_or("mixed"),
          .source = "naim-node connect-hostd",
      });
      std::cout << "registered hostd node=" << *node_name << "\n";
      return 0;
    }

    if (command == "install") {
      if (args.size() < 2) {
        throw std::runtime_error("install requires role");
      }
      const LauncherCommandLine install_command_line(command_line.Tail(2));
      const LauncherInstallOptionsReader options(*install_layout_resolver_);
      const auto show = [](const InstallResult& result) {
        std::cout << InstallResultText::Of(result, InstalledProgram::kNaimNode);
        return 0;
      };
      if (args[1] == "controller") {
        return show(install_service_->InstallController(
            options.Controller(self_path, install_command_line)));
      }
      if (args[1] == "hostd") {
        return show(
            install_service_->InstallHostd(options.Hostd(self_path, install_command_line)));
      }
      if (args[1] == "connector") {
        return show(install_service_->InstallConnector(
            options.Connector(self_path, install_command_line)));
      }
      throw std::runtime_error("unknown install role '" + args[1] + "'");
    }

    if (command == "service") {
      if (args.size() < 3) {
        throw std::runtime_error("service requires action and role");
      }
      RunServiceCommand(args[1], args[2],
                        LauncherInstallOptionsReader(*install_layout_resolver_)
                            .Service(LauncherCommandLine(command_line.Tail(3))));
      return 0;
    }

    if (command == "run") {
      if (args.size() < 2) {
        throw std::runtime_error("run requires role");
      }
      const LauncherRunOptionsReader options(*install_layout_resolver_, *config_loader_);
      if (args[1] == "controller") {
        const std::filesystem::path controller_binary =
            path_resolver_->ResolveSiblingBinary(self_path, "naim-controller");
        return run_service_->RunController(
            *signal_manager_,
            self_path,
            controller_binary,
            options.Controller(command_line));
      }
      if (args[1] == "hostd") {
        const std::filesystem::path hostd_binary =
            path_resolver_->ResolveSiblingBinary(self_path, "naim-hostd");
        return run_service_->RunHostd(
            *signal_manager_,
            hostd_binary,
            self_path,
            options.Hostd(command_line));
      }
      if (args[1] == "connector") {
        const std::filesystem::path server_connector_binary =
          path_resolver_->ResolveSiblingBinary(self_path, "naim-server-connector");
        return run_service_->RunConnectorServer(
          *signal_manager_,
          server_connector_binary,
          self_path,
          options.Connector(command_line));
      }
      throw std::runtime_error("unknown run role '" + args[1] + "'");
    }
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << "\n";
    return 1;
  }

  command_line.PrintUsage(std::cout);
  return 1;
}

void LauncherCompositionRoot::RunServiceCommand(
    const std::string& action, const std::string& role, const ServiceOptions& options) const {
  if (action != "status") {
    install_service_->ControlServices(action, role, options);
    if (action == "verify") {
      std::cout << "verified units for role=" << role << "\n";
    }
    return;
  }
  std::cout << InstallResultText::Of(install_service_->ServiceStates(role, options));
  if (!options.skip_systemctl) {
    std::cout.flush();
    install_service_->ShowServices(role);
  }
}

}  // namespace naim::launcher
