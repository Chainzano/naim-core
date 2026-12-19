#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "naim/install/cli/launcher_command_line.h"
#include "naim/install/config/generated_config_loader.h"
#include "naim/install/config/install_layout.h"
#include "naim/install/config/launcher_options.h"
#include "naim/install/config/installed_program.h"
#include "naim/install/platform/process_runner.h"

namespace naim::launcher {

class LauncherInstallService {
 public:
  LauncherInstallService(
      const InstallLayoutResolver& install_layout_resolver,
      const ProcessRunner& process_runner,
      InstalledProgram program = InstalledProgram::kNaimNode);

  InstallLayout ParseLayout(const LauncherCommandLine& command_line) const;
  void InstallController(const std::filesystem::path& self_path, const LauncherCommandLine& command_line) const;
  void InstallHostd(const std::filesystem::path& self_path, const LauncherCommandLine& command_line) const;
  void InstallConnector(const std::filesystem::path& self_path, const LauncherCommandLine& command_line) const;

  void ServiceCommand(
      const std::string& action,
      const std::string& role,
      const LauncherCommandLine& command_line) const;

 private:
  std::string RenderConfigToml(
    const ControllerInstallOptions* controller,
    const HostdInstallOptions* hostd,
    const ConnectorInstallOptions *connector,
    const std::filesystem::path& controller_private_key,
    const std::filesystem::path& controller_public_key,
    const std::filesystem::path& hostd_private_key,
    const std::filesystem::path& hostd_public_key,
    const std::string& controller_fingerprint) const;
  // The value of the flag for a service file. Throws for a character that the
  // file cannot have.
  static std::string AddressList(const LauncherCommandLine& command_line,
                                 const std::string& flag);
  std::string RenderControllerUnit(
      const ControllerInstallOptions& options,
      const std::filesystem::path& config_path) const;
  std::string RenderHostdUnit(
      const HostdInstallOptions& options,
      const std::filesystem::path& config_path) const;
  // A one-shot unit that mounts the managed disks and installs the network
  // guards of the applied state before Docker starts the containers at boot.
  std::string RenderHostStateRestoreUnit(
      const HostdInstallOptions& options,
      const std::filesystem::path& config_path) const;
  // Writes and enables the restore unit. A user service layout has no root
  // and no Docker ordering, so it gets no restore unit.
  void InstallHostStateRestoreUnit(
      const HostdInstallOptions& options,
      bool skip_systemctl) const;
  std::string RenderConnectorUnit(
    const ConnectorInstallOptions& options,
    const std::filesystem::path& config_path) const;
  std::vector<std::string> ParseRoleTargets(const std::string& role) const;
  void MaybeRunSystemctl(
      const std::vector<std::string>& units,
      const std::vector<std::string>& actions,
      bool skip_systemctl) const;
  void EnsureKeypair(
      const std::filesystem::path& private_key_path,
      const std::filesystem::path& public_key_path) const;
  std::string ComputePublicKeyFingerprint(const std::filesystem::path& public_key_path) const;
  std::string ReadTextFile(const std::filesystem::path& path) const;
  void WriteTextFile(const std::filesystem::path& path, const std::string& content) const;
  std::string Trim(const std::string& value) const;
  std::string ShellEscape(const std::string& value) const;
  std::string DefaultInternalListenHost() const;

  const InstallLayoutResolver& install_layout_resolver_;
  // The command of a service of naim-cli. The old program gets its own command.
  std::string NaimCliCommand(
      const std::filesystem::path& binary_path,
      const std::string& command,
      const std::filesystem::path& config_path) const;

  const ProcessRunner& process_runner_;
  InstalledProgram program_;
};

}  // namespace naim::launcher
