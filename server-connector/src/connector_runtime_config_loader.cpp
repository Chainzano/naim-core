
#include "naim/connector/connector_runtime_config_loader.h"
#include <cstdlib>

namespace naim::connector_server {

ConnectorRuntimeConfig
ConnectorRuntimeConfigLoader::LoadFromEnvironment() const {
  ConnectorRuntimeConfig config;
  config.service_id =
      GetEnvOr("NAIM_CONNECTOR_SERVICE_ID", "connector_default");
  config.listen_host = GetEnvOr("NAIM_CONNECTOR_LISTEN_HOST", "127.0.0.1");
  config.listen_port = GetEnvIntOr("NAIM_CONNECTOR_PORT", 18300);
  config.db_path = GetEnvOr("NAIM_CONNECTOR_DB_PATH", "");
  config.status_history_limit =
      GetEnvIntOr("NAIM_CONNECTOR_STATUS_HISTORY_LIMIT", 512);
  config.routes_file = GetEnvOr("NAIM_CONNECTOR_ROUTES_FILE", "");
  return config;
}

std::string ConnectorRuntimeConfigLoader::GetEnvOr(const char *name,
                                                   const char *fallback) {
  const char *value = std::getenv(name);
  return value != nullptr && *value != '\0' ? std::string(value)
                                            : std::string(fallback);
}

int ConnectorRuntimeConfigLoader::GetEnvIntOr(const char *name, int fallback) {
  const char *value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return std::stoi(value);
}

} // namespace naim::connector_server
