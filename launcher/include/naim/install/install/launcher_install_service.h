#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "naim/install/config/install_layout.h"
#include "naim/install/config/install_options.h"
#include "naim/install/config/install_result.h"
#include "naim/install/config/installed_program.h"
#include "naim/install/config/service_state.h"
#include "naim/install/platform/process_runner.h"

namespace naim::launcher {

// Writes the configuration and the systemd units of a node and controls its
// services. It does not write to the terminal, but systemctl does this.
class LauncherInstallService {
 public:
  LauncherInstallService(
      const InstallLayoutResolver& install_layout_resolver,
      const ProcessRunner& process_runner,
      InstalledProgram program = InstalledProgram::kNaimNode);

  // Each installation replaces the configuration file. NodeInstallService checks
  // the roles first. Throws InstallOptionsError before it changes a file.
  InstallResult InstallController(ControllerInstallOptions options) const;
  InstallResult InstallHostd(HostdInstallOptions options) const;
  InstallResult InstallConnector(const ConnectorInstallOptions& options) const;

  // The services of a role have the names "controller", "hostd", "connector" and
  // "controller-hostd".
  std::vector<ServiceState> ServiceStates(
      const std::string& role, const ServiceOptions& options) const;
  // The state that systemd gives a service, for example "active" or "failed".
  // Empty without systemctl.
  std::string ActiveState(const std::string& unit) const;
  // "systemctl status" in the terminal. Throws if a service does not work.
  void ShowServices(const std::string& role) const;
  // `action`: start, stop, restart, verify or uninstall.
  void ControlServices(
      const std::string& action,
      const std::string& role,
      const ServiceOptions& options) const;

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
  // Throws for a character that a service file cannot have.
  static void CheckAddresses(const std::string& list, const std::string& name);
  static void MakeFolders(const InstallLayout& layout);
  std::string StatusCommand(const InstallLayout& layout, const std::string& service) const;
  // Copies the key to a file that only the owner can read.
  void StoreOnboardingKey(const InstallLayout& layout, ControlNodeConnection& connection) const;
  void VerifyServices(const std::string& role, const ServiceOptions& options) const;
  void UninstallServices(
      const std::vector<std::string>& units, const ServiceOptions& options) const;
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
  static std::string SystemctlCommand();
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
