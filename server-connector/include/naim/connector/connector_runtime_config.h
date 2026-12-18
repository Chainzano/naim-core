#pragma once
#include <string>

namespace naim::connector_server {
struct ConnectorRuntimeConfig {
  std::string service_id = "connector_default";
  std::string listen_host = "127.0.0.1";
  int listen_port = 18300;
  std::string db_path;
  int status_history_limit = 512;
  std::string routes_file;
};
} // namespace naim::connector_server
