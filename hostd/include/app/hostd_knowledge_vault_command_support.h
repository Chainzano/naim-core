#pragma once

#include <sstream>
#include <string>

#include "app/hostd_command_support.h"

namespace naim::hostd {

class HostdKnowledgeVaultCommandSupport final {
 public:
  std::string BuildRunCommand(
      const HostdCommandSupport& command_support,
      const std::string& docker,
      const std::string& container_name,
      const std::string& endpoint_host,
      int port,
      const std::string& service_root,
      const std::string& service_id,
      const std::string& node_name,
      const std::string& image,
      const std::string& rocksdb_max_open_files = "256") const {
    const auto quote = [&](const std::string& value) {
      return command_support.ShellQuote(value);
    };
    std::ostringstream run_command;
    run_command
        << docker << " run -d"
        << " --name " << quote(container_name)
        << " --restart unless-stopped"
        << " --ulimit nofile=65535:65535"
        << " -p " << quote(endpoint_host + ":" + std::to_string(port) + ":" +
                            std::to_string(port))
        << " -v " << quote(service_root) << ":/naim/knowledge"
        << " -e " << quote("NAIM_KNOWLEDGE_SERVICE_ID=" + service_id)
        << " -e " << quote("NAIM_NODE_NAME=" + node_name)
        << " -e " << quote("NAIM_KNOWLEDGE_LISTEN_HOST=0.0.0.0")
        << " -e " << quote("NAIM_KNOWLEDGE_PORT=" + std::to_string(port))
        << " -e " << quote("NAIM_KNOWLEDGE_STORE_PATH=/naim/knowledge/store")
        << " -e " << quote("NAIM_KNOWLEDGE_STATUS_PATH=/naim/knowledge/runtime-status.json")
        << " -e " << quote("NAIM_KNOWLEDGE_ROCKSDB_MAX_OPEN_FILES=" + rocksdb_max_open_files)
        << " " << quote(image);
    return run_command.str();
  }
};

}  // namespace naim::hostd
