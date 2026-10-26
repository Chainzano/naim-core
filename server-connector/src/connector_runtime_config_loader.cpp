
#include <cstdlib>
#include <connector_runtime_config_loader.h>

namespace naim::connector_server {

ConnectorRuntimeConfig ConnectorRuntimeConfigLoader::LoadFromEnvironment() const {
  ConnectorRuntimeConfig config;
  config.service_id = GetEnvOr("NAIM_CONNECTOR_SERVICE_ID", "connector_default");
  config.listen_host = GetEnvOr("NAIM_CONNECTOR_LISTEN_HOST", "127.0.0.1");
  config.listen_port = GetEnvIntOr("NAIM_CONNECTOR_PORT", 18300);
  // The WS/proxy port must be configurable too. Previously this env var was
  // ignored, so the WS listener was always pinned to the compiled default
  // (18301); nodes configured to dial a different --connector-proxy-port could
  // never reach the proxy, the pair never became "Ready" on the controller,
  // and delegation silently fell back to a local create.
  config.listen_proxy_port = GetEnvIntOr("NAIM_CONNECTOR_PROXY_PORT", 18301);
  config.db_path = GetEnvOr("NAIM_CONNECTOR_DB_PATH", "");
  config.status_history_limit =
      GetEnvIntOr("NAIM_CONNECTOR_STATUS_HISTORY_LIMIT", 5000);
    return config;
}

std::string ConnectorRuntimeConfigLoader::GetEnvOr(
    const char* name,
    const char* fallback) {
  const char* value = std::getenv(name);
  return value != nullptr && *value != '\0' ? std::string(value) : std::string(fallback);
}

int ConnectorRuntimeConfigLoader::GetEnvIntOr(const char* name, int fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return std::stoi(value);
}

}  // namespace naim::knowledge_runtime
