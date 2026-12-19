#include "naim/launcher/launcher_run_options_reader.h"

#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>

#include "naim/install/config/install_options.h"
#include "naim/launcher/launcher_install_options_reader.h"

namespace naim::launcher {

ControllerRunOptions LauncherRunOptionsReader::Controller(
    const LauncherCommandLine& command_line) const {
  ControllerRunOptions options;
  options.mode = Mode(command_line);
  const auto config = LoadConfig();
  const auto& controller = config.controller;
  const auto& hostd = config.hostd;
  options.db_path = PathOf(command_line, "--db", controller.db_path,
                           install_layout_resolver_.DefaultControllerDbPath());
  options.artifacts_root = PathOf(command_line, "--artifacts-root", controller.artifacts_root,
                                  install_layout_resolver_.DefaultArtifactsRoot());
  options.listen_host = command_line.FindFlagValue("--listen-host")
                            .value_or(controller.listen_host.value_or(options.listen_host));
  options.listen_port = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--listen-port"),
      controller.listen_port.value_or(options.listen_port));
  options.connector_host =
      command_line.FindFlagValue("--connector-host")
          .value_or(config.connector.listen_host.value_or(options.connector_host));
  options.connector_port = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--connector-port"),
      config.connector.listen_port.value_or(options.connector_port));
  options.internal_listen_host = command_line.FindFlagValue("--internal-listen-host")
                                     .value_or(controller.internal_listen_host.value_or(""));
  options.skills_factory_listen_port = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--skills-factory-listen-port"),
      options.skills_factory_listen_port);
  options.hostd_compose_mode =
      command_line.FindFlagValue("--hostd-compose-mode")
          .value_or(hostd.compose_mode.value_or(options.hostd_compose_mode));
  options.node_name = command_line.FindFlagValue("--node").value_or(
      hostd.node_name.value_or(options.node_name));
  options.runtime_root = PathOf(command_line, "--runtime-root", hostd.runtime_root,
                                install_layout_resolver_.DefaultRuntimeRoot());
  options.state_root = PathOf(command_line, "--state-root", hostd.state_root,
                              install_layout_resolver_.DefaultHostdStateRoot());
  options.storage_root = PathOf(command_line, "--storage-root", hostd.storage_root,
                                AgentRoleOptions{}.storage_root)
                             .string();
  options.with_hostd = command_line.HasFlag("--with-hostd") ||
                       (!command_line.HasFlag("--without-hostd") &&
                        controller.local_hostd_enabled.value_or(false));
  options.with_connector = command_line.HasFlag("--with-connector") ||
                           (!command_line.HasFlag("--without-connector") &&
                            controller.connector_enabled.value_or(false));
  options.hostd_poll_interval_sec = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--poll-interval-sec"), options.hostd_poll_interval_sec);
  return options;
}

HostdRunOptions LauncherRunOptionsReader::Hostd(const LauncherCommandLine& command_line) const {
  HostdRunOptions options;
  options.mode = Mode(command_line);
  const auto hostd = LoadConfig().hostd;
  options.db_path = command_line.FindFlagValue("--db").value_or("");
  options.controller_url =
      command_line.FindFlagValue("--controller").value_or(hostd.controller_url.value_or(""));
  options.controller_fingerprint =
      command_line.FindFlagValue("--controller-fingerprint")
          .value_or(hostd.trusted_controller_fingerprint.value_or(""));
  options.onboarding_key =
      command_line.FindFlagValue("--onboarding-key").value_or(hostd.onboarding_key.value_or(""));
  options.onboarding_key_file =
      PathOf(command_line, "--onboarding-key-file", hostd.onboarding_key_file, "");
  options.node_name = command_line.FindFlagValue("--node").value_or(
      hostd.node_name.value_or(options.node_name));
  options.runtime_root = PathOf(command_line, "--runtime-root", hostd.runtime_root,
                                install_layout_resolver_.DefaultRuntimeRoot());
  options.state_root = PathOf(command_line, "--state-root", hostd.state_root,
                              install_layout_resolver_.DefaultHostdStateRoot());
  options.storage_root =
      PathOf(command_line, "--storage-root", hostd.storage_root, StorageRootOfNodeConfig())
          .string();
  options.host_private_key_path =
      PathOf(command_line, "--host-private-key", hostd.host_private_key, "");
  options.compose_mode =
      command_line.FindFlagValue("--compose-mode").value_or(options.compose_mode);
  options.poll_interval_sec = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--poll-interval-sec"), options.poll_interval_sec);
  options.inventory_scan_interval_sec = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--inventory-scan-interval-sec"),
      hostd.inventory_scan_interval_sec.value_or(options.inventory_scan_interval_sec));
  options.managed_disk_trim_interval_sec = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--managed-disk-trim-interval-sec"),
      hostd.managed_disk_trim_interval_sec.value_or(options.managed_disk_trim_interval_sec));
  return options;
}

ConnectorRunOptions LauncherRunOptionsReader::Connector(
    const LauncherCommandLine& command_line) const {
  ConnectorRunOptions options;
  options.mode = Mode(command_line);
  const auto connector = LoadConfig().connector;
  options.listen_host = command_line.FindFlagValue("--listen-host")
                            .value_or(connector.listen_host.value_or(options.listen_host));
  options.listen_port = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--listen-port"),
      connector.listen_port.value_or(options.listen_port));
  return options;
}

GeneratedConfig LauncherRunOptionsReader::LoadConfig() const {
  const auto path = config_loader_.ResolveConfigPathFromEnvOrDefault();
  return path ? config_loader_.Load(*path) : GeneratedConfig{};
}

RunMode LauncherRunOptionsReader::Mode(const LauncherCommandLine& command_line) const {
  const char* service = std::getenv("NAIM_SERVICE_MODE");
  return {.layout = LauncherInstallOptionsReader(install_layout_resolver_).Layout(command_line),
          .service = service != nullptr && std::string(service) == "1",
          .foreground = command_line.HasFlag("--foreground") ||
                        command_line.HasFlag("--skip-systemctl")};
}

std::filesystem::path LauncherRunOptionsReader::PathOf(
    const LauncherCommandLine& command_line, const std::string& flag,
    const std::optional<std::filesystem::path>& installed,
    const std::filesystem::path& fallback) {
  if (const auto value = command_line.FindFlagValue(flag)) {
    return *value;
  }
  return installed.value_or(fallback);
}

std::string LauncherRunOptionsReader::StorageRootOfNodeConfig() {
  const std::string fallback = "/var/lib/naim";
  const char* path = std::getenv("NAIM_NODE_CONFIG_PATH");
  if (path == nullptr || *path == '\0' || !std::filesystem::exists(path)) {
    return fallback;
  }
  std::ifstream input(path);
  const auto config = nlohmann::json::parse(input, nullptr, false);
  if (!config.is_object()) {
    return fallback;
  }
  for (const auto* name : {"/paths/storage_root", "/storage_root"}) {
    const nlohmann::json::json_pointer pointer(name);
    if (config.contains(pointer) && config.at(pointer).is_string()) {
      return config.at(pointer).get<std::string>();
    }
  }
  return fallback;
}

}  // namespace naim::launcher
