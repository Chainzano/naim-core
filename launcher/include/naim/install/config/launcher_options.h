#pragma once

#include <filesystem>
#include <string>

#include "naim/install/config/install_layout.h"

namespace naim::launcher {

namespace fs = std::filesystem;

struct ControllerInstallOptions {
  InstallLayout layout;
  fs::path binary_path;
  std::string listen_host = "127.0.0.1";
  int listen_port = 18080;
  std::string connector_host = "127.0.0.1";
  int connector_port = 18300;
  std::string internal_listen_host;
  bool with_hostd = false;
  bool with_connector = false;

  std::string compose_mode = "exec";
  std::string node_name = "local-hostd";
  // More addresses for the MCP endpoint, with a comma between them.
  std::string mcp_allowed_hosts;
  std::string mcp_allowed_origins;
};

struct HostdInstallOptions {
  InstallLayout layout;
  fs::path binary_path;
  std::string controller_url;
  std::string controller_fingerprint;
  std::string onboarding_key;
  std::string node_name;
  std::string transport_mode = "out";
  std::string execution_mode = "mixed";
  std::string listen_address;
  std::string storage_root = "/var/lib/naim/storage";
  std::string compose_mode = "exec";
  int inventory_scan_interval_sec = 3600;
  int managed_disk_trim_interval_sec = 3600;
  std::string controller_internal_host;
  fs::path onboarding_key_file;
  // The roles that the node asks for, for example "compute,storage".
  std::string roles;
};

struct ConnectorInstallOptions {
  InstallLayout layout;
  fs::path binary_path;
  std::string node_name;
  std::string listen_host = "127.0.0.1";
  int listen_port = 18300;
};

struct ControllerRunOptions {
  fs::path db_path;
  fs::path artifacts_root;
  std::string listen_host = "127.0.0.1";
  int listen_port = 18080;
  std::string connector_host = "127.0.0.1";
  int connector_port = 18300;
  std::string internal_listen_host;
  std::string skills_factory_listen_host = "127.0.0.1";
  int skills_factory_listen_port = 18082;
  bool with_hostd = false;
  bool with_connector = false;

  std::string hostd_compose_mode = "exec";
  std::string node_name = "local-hostd";
  fs::path runtime_root;
  fs::path state_root;
  std::string storage_root;
  int hostd_poll_interval_sec = 1;
};

struct HostdRunOptions {
  fs::path db_path;
  std::string controller_url;
  std::string controller_fingerprint;
  std::string onboarding_key;
  std::string node_name;
  std::string storage_root;
  fs::path runtime_root;
  fs::path state_root;
  fs::path host_private_key_path;
  std::string compose_mode = "exec";
  int poll_interval_sec = 2;
  int inventory_scan_interval_sec = 3600;
  int managed_disk_trim_interval_sec = 3600;
  fs::path onboarding_key_file;
};

struct ConnectorRunOptions {
  std::string node_name;
  std::string listen_host;
  int listen_port = 18300;

};

}  // namespace naim::launcher
