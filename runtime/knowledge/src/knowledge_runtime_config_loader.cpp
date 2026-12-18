#include "naim/runtime/knowledge/knowledge_runtime_config_loader.h"

#include <cstdlib>

namespace naim::knowledge_runtime {

KnowledgeRuntimeConfig KnowledgeRuntimeConfigLoader::LoadFromEnvironment() const {
  KnowledgeRuntimeConfig config;
  config.service_id = GetEnvOr("NAIM_KNOWLEDGE_SERVICE_ID", "kv_default");
  config.node_name = GetEnvOr("NAIM_NODE_NAME", "unknown");
  config.store_path = GetEnvOr("NAIM_KNOWLEDGE_STORE_PATH", "/naim/knowledge/store");
  const std::string read_only = GetEnvOr("NAIM_KNOWLEDGE_READ_ONLY", "0");
  config.read_only = read_only == "1" || read_only == "true" || read_only == "yes";
  config.index_links_path =
      GetEnvOr("NAIM_KNOWLEDGE_INDEX_LINKS_PATH",
               config.read_only ? "/naim/derived/index-links" : "");
  config.status_path = GetEnvOr(
      "NAIM_KNOWLEDGE_STATUS_PATH",
      config.read_only ? "/tmp/naim-knowledge-archive-status.json"
                       : "/naim/knowledge/status.json");
  config.ready_path = GetEnvOr("NAIM_READY_FILE", "/tmp/naim-ready");
  config.listen_host = GetEnvOr("NAIM_KNOWLEDGE_LISTEN_HOST", "127.0.0.1");
  config.port = GetEnvIntOr("NAIM_KNOWLEDGE_PORT", 18200);
  config.service_token_file = GetEnvOr("NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE", "");
  const std::string protected_plane = GetEnvOr("NAIM_PLANE_PROTECTED", "0");
  config.protected_plane =
      protected_plane == "1" || protected_plane == "true" || protected_plane == "yes";
  return config;
}

std::string KnowledgeRuntimeConfigLoader::GetEnvOr(
    const char* name,
    const char* fallback) {
  const char* value = std::getenv(name);
  return value != nullptr && *value != '\0' ? std::string(value) : std::string(fallback);
}

int KnowledgeRuntimeConfigLoader::GetEnvIntOr(const char* name, int fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return std::stoi(value);
}

}  // namespace naim::knowledge_runtime
