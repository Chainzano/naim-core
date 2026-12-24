#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "naim/install/config/install_layout.h"

namespace naim::launcher {

namespace fs = std::filesystem;

// The role control: the server of the platform.
struct ControlRoleOptions {
  std::string listen_host = "127.0.0.1";
  int listen_port = 18080;
  // The address for the containers of this computer. Empty: the installation
  // uses a private IPv4 address or falls back to loopback.
  std::string internal_listen_host;
  // More addresses for the MCP endpoint, with a comma between them.
  std::string mcp_allowed_hosts;
  std::string mcp_allowed_origins;
};

// The roles compute and storage: one agent does the work of both.
struct AgentRoleOptions {
  // The roles that the node asks for. Without one, the control node decides.
  bool compute = false;
  bool storage = false;
  std::string storage_root = "/var/lib/naim/storage";
  std::string execution_mode = "mixed";
  std::string compose_mode = "exec";
  int inventory_scan_interval_sec = 3600;
  // nullopt: one day next to the role control, one hour on another computer.
  std::optional<int> managed_disk_trim_interval_sec;
};

// How an agent finds a control node on another computer.
struct ControlNodeConnection {
  std::string controller_url;
  std::string controller_fingerprint;
  // The address of the control node for the containers. Empty: the IPv4 address
  // in controller_url.
  std::string controller_internal_host;
  // The key for the first connection, or a file with it. The installation
  // copies the key to the state folder.
  std::string onboarding_key;
  std::optional<fs::path> onboarding_key_file;
  // Which side opens the connection: "out", "in" or "hybrid".
  std::string transport_mode = "out";
  std::string listen_address;
};

struct ConnectorRoleOptions {
  std::string listen_host = "127.0.0.1";
  int listen_port = 18300;
};

// What each installation needs.
struct InstallTarget {
  InstallLayout layout;
  // The program that the services start.
  fs::path binary_path;
  // Only write the files.
  bool skip_systemctl = false;
};

struct ControllerInstallOptions {
  InstallTarget target;
  std::string node_name = "local-hostd";
  ControlRoleOptions control;
  std::optional<AgentRoleOptions> agent;
  std::optional<ConnectorRoleOptions> connector;
};

struct HostdInstallOptions {
  InstallTarget target;
  std::string node_name = "local-hostd";
  AgentRoleOptions agent;
  ControlNodeConnection connection;
};

struct ConnectorInstallOptions {
  InstallTarget target;
  std::string node_name;
  ConnectorRoleOptions connector;
};

struct ServiceOptions {
  fs::path systemd_dir;
  bool skip_systemctl = false;
};

}  // namespace naim::launcher
