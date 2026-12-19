#include "naim/launcher/launcher_install_options_reader.h"

#include <utility>

namespace naim::launcher {

InstallLayout LauncherInstallOptionsReader::Layout(const LauncherCommandLine& command_line) const {
  InstallLayout layout = install_layout_resolver_.DefaultInstallLayout();
  for (const auto& [flag, path] : {std::pair{"--config", &layout.config_path},
                                   std::pair{"--state-root", &layout.state_root},
                                   std::pair{"--log-root", &layout.log_root},
                                   std::pair{"--systemd-dir", &layout.systemd_dir}}) {
    if (const auto value = command_line.FindFlagValue(flag)) {
      *path = *value;
    }
  }
  return layout;
}

ControllerInstallOptions LauncherInstallOptionsReader::Controller(
    const std::filesystem::path& self_path, const LauncherCommandLine& command_line) const {
  ControllerInstallOptions options;
  options.target = Target(self_path, command_line);
  options.node_name = command_line.FindFlagValue("--node").value_or(options.node_name);
  auto& control = options.control;
  control.listen_host = command_line.FindFlagValue("--listen-host").value_or(control.listen_host);
  control.listen_port = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--listen-port"), control.listen_port);
  control.internal_listen_host = command_line.FindFlagValue("--internal-listen-host").value_or("");
  control.mcp_allowed_hosts = command_line.FindFlagValue("--mcp-allowed-hosts").value_or("");
  control.mcp_allowed_origins = command_line.FindFlagValue("--mcp-allowed-origins").value_or("");
  if (command_line.HasFlag("--with-hostd")) {
    options.agent = Agent(command_line);
  }
  if (command_line.HasFlag("--with-connector")) {
    ConnectorRoleOptions connector;
    connector.listen_host =
        command_line.FindFlagValue("--connector-host").value_or(connector.listen_host);
    connector.listen_port = LauncherCommandLine::ParseIntValue(
        command_line.FindFlagValue("--connector-port"), connector.listen_port);
    options.connector = connector;
  }
  return options;
}

HostdInstallOptions LauncherInstallOptionsReader::Hostd(
    const std::filesystem::path& self_path, const LauncherCommandLine& command_line) const {
  HostdInstallOptions options;
  options.target = Target(self_path, command_line);
  options.agent = Agent(command_line);
  options.node_name = command_line.FindFlagValue("--node").value_or(options.node_name);
  auto& connection = options.connection;
  connection.controller_url = command_line.FindFlagValue("--controller").value_or("");
  connection.controller_fingerprint =
      command_line.FindFlagValue("--controller-fingerprint").value_or("");
  connection.controller_internal_host =
      command_line.FindFlagValue("--controller-internal-host").value_or("");
  connection.onboarding_key = command_line.FindFlagValue("--onboarding-key").value_or("");
  connection.onboarding_key_file = command_line.FindFlagValue("--onboarding-key-file");
  connection.transport_mode =
      command_line.FindFlagValue("--transport").value_or(connection.transport_mode);
  connection.listen_address = command_line.FindFlagValue("--listen").value_or("");
  return options;
}

ConnectorInstallOptions LauncherInstallOptionsReader::Connector(
    const std::filesystem::path& self_path, const LauncherCommandLine& command_line) const {
  ConnectorInstallOptions options;
  options.target = Target(self_path, command_line);
  auto& connector = options.connector;
  connector.listen_host =
      command_line.FindFlagValue("--listen-host").value_or(connector.listen_host);
  connector.listen_port = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--listen-port"), connector.listen_port);
  return options;
}

ServiceOptions LauncherInstallOptionsReader::Service(
    const LauncherCommandLine& command_line) const {
  return {.systemd_dir = Layout(command_line).systemd_dir,
          .skip_systemctl = command_line.HasFlag("--skip-systemctl")};
}

InstallTarget LauncherInstallOptionsReader::Target(const std::filesystem::path& self_path,
                                                   const LauncherCommandLine& command_line) const {
  return {.layout = Layout(command_line),
          .binary_path = self_path,
          .skip_systemctl = command_line.HasFlag("--skip-systemctl")};
}

AgentRoleOptions LauncherInstallOptionsReader::Agent(const LauncherCommandLine& command_line) {
  AgentRoleOptions agent;
  agent.storage_root = command_line.FindFlagValue("--storage-root").value_or(agent.storage_root);
  agent.execution_mode =
      command_line.FindFlagValue("--execution-mode").value_or(agent.execution_mode);
  agent.compose_mode = command_line.FindFlagValue("--compose-mode").value_or(agent.compose_mode);
  agent.inventory_scan_interval_sec = LauncherCommandLine::ParseIntValue(
      command_line.FindFlagValue("--inventory-scan-interval-sec"),
      agent.inventory_scan_interval_sec);
  if (const auto interval = command_line.FindFlagValue("--managed-disk-trim-interval-sec")) {
    agent.managed_disk_trim_interval_sec = LauncherCommandLine::ParseIntValue(interval, 0);
  }
  return agent;
}

}  // namespace naim::launcher
