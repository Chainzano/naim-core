#pragma once

#include <filesystem>
#include <sstream>
#include <string>

#include "app/hostd_command_support.h"

namespace naim::hostd {

class HostdKnowledgeVaultCommandSupport final {
 public:
  std::filesystem::path StorePath(const std::filesystem::path& service_root) const {
    return service_root / "store";
  }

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
      const std::string& rocksdb_max_open_files = "256",
      const std::string& log_driver = {},
      const std::string& log_max_size = {},
      const std::string& log_max_file = {},
      const std::string& log_compress = {}) const {
    const auto quote = [&](const std::string& value) {
      return command_support.ShellQuote(value);
    };
    std::ostringstream run_command;
    run_command
        << docker << " run -d"
        << " --name " << quote(container_name)
        << " --restart unless-stopped"
        << " --ulimit nofile=65535:65535";
    if (!log_driver.empty()) {
      run_command << " --log-driver " << quote(log_driver);
      if (!log_max_size.empty())
        run_command << " --log-opt " << quote("max-size=" + log_max_size);
      if (!log_max_file.empty())
        run_command << " --log-opt " << quote("max-file=" + log_max_file);
      if (!log_compress.empty())
        run_command << " --log-opt " << quote("compress=" + log_compress);
    }
    run_command
        << " -p " << quote(endpoint_host + ":" + std::to_string(port) + ":" +
                            std::to_string(port));
    if (endpoint_host != "127.0.0.1" && endpoint_host != "localhost" &&
        endpoint_host != "::1") {
      run_command << " -p " << quote("127.0.0.1:" + std::to_string(port) + ":" +
                                      std::to_string(port));
    }
    run_command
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
