#pragma once

#include <filesystem>
#include <optional>

#include "naim/install/config/install_result.h"
#include "naim/install/config/launcher_options.h"
#include "naim/install/install/launcher_install_service.h"
#include "naim/install/platform/process_runner.h"
#include "naim/install/platform/signal_manager.h"

namespace naim::launcher {

class LauncherRunService {
 public:
  LauncherRunService(
      const ProcessRunner& process_runner,
      const LauncherInstallService& install_service);

  int RunController(
      SignalManager& signal_manager,
      const std::filesystem::path& self_path,
      const std::filesystem::path& controller_binary,
      ControllerRunOptions options) const;

  int RunConnectorServer(
    SignalManager& signal_manager,
    const std::filesystem::path& connector_binary,
    const std::filesystem::path& self_path,
    const ConnectorRunOptions& options) const;

  int RunHostd(
      SignalManager& signal_manager,
      const std::filesystem::path& hostd_binary,
      const std::filesystem::path& self_path,
      HostdRunOptions options) const;

 private:
  // The program installs a service and ends, in place of the work in the
  // terminal.
  bool InstallsService(const RunMode& mode) const;
  static void Show(const InstallResult& result);
  // Moves the key from the options to a file that only the owner can read.
  static void WriteOnboardingKey(HostdRunOptions& options);
  int RunHostdLoop(
      SignalManager& signal_manager,
      const std::filesystem::path& hostd_binary,
      const HostdRunOptions& options) const;

   int RunConnectorLoop(
     SignalManager& signal_manager,
     const std::filesystem::path& connector_binary,
     const ConnectorRunOptions& options) const;

  void PrepareControllerRuntime(
      const std::filesystem::path& owner_probe_path,
      const ControllerRunOptions& options) const;
  int RunControllerSupervisor(
      SignalManager& signal_manager,
      const std::filesystem::path& self_path,
      const std::filesystem::path& controller_binary,
      const ControllerRunOptions& options) const;
  void PrepareSharedStateAccess(
      const std::filesystem::path& owner_probe_path,
      const std::filesystem::path& db_path) const;
  std::optional<unsigned int> ResolveSharedStateGroupId(
      const std::filesystem::path& owner_probe_path) const;
  void EnsureSharedDirectoryAccess(
      const std::filesystem::path& path,
      unsigned int group_id) const;
  void EnsureSharedFileAccess(
      const std::filesystem::path& path,
      unsigned int group_id) const;
  std::string DefaultInternalListenHost() const;
  std::string Trim(const std::string& value) const;
  std::string ReadTextFile(const std::filesystem::path& path) const;
  std::string ComputePublicKeyFingerprint(const std::filesystem::path& public_key_path) const;

  const ProcessRunner& process_runner_;
  const LauncherInstallService& install_service_;
};

}  // namespace naim::launcher
