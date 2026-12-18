#pragma once

#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/host/app/hostd_command_support.h"

namespace naim::hostd {

class HostdKnowledgeVaultCommandSupport final {
 public:
  std::filesystem::path StorePath(const std::filesystem::path& service_root) const {
    return service_root / "store";
  }

  std::string BuildRunCommand(
      const HostdCommandSupport& command_support, const std::string& docker,
      const std::string& container_name, const std::string& endpoint_host,
      int port, const std::string& service_root, const std::string& service_id,
      const std::string& node_name, const std::string& service_token_file,
      const std::string& image,
      const std::string& rocksdb_max_open_files = "256",
      const std::string& log_driver = {}, const std::string& log_max_size = {},
      const std::string& log_max_file = {},
      const std::string& log_compress = {},
      const std::string& malloc_arena_max = "4",
      const std::string& malloc_trim_threshold_bytes = "131072",
      bool read_only = false,
      const std::vector<std::string>& additional_endpoint_hosts = {}) const {
    if (!std::filesystem::path(service_token_file).is_absolute() ||
        std::filesystem::path(service_token_file).filename().empty() ||
        service_token_file.find_first_of(":\r\n") != std::string::npos ||
        service_token_file.find('\0') != std::string::npos) {
      throw std::invalid_argument(
          "knowledge vault needs an operator service key file");
    }
    if (read_only &&
        (endpoint_host != "127.0.0.1" || !additional_endpoint_hosts.empty())) {
      throw std::invalid_argument("read-only knowledge archives must use local loopback");
    }
    const std::string effective_malloc_arena_max = BoundedDecimal(
        malloc_arena_max, "malloc_arena_max", 1, 64);
    const std::string effective_malloc_trim_threshold_bytes = BoundedDecimal(
        malloc_trim_threshold_bytes,
        "malloc_trim_threshold_bytes",
        4096,
        1024ULL * 1024ULL * 1024ULL);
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
    for (const auto& host : additional_endpoint_hosts) {
      if (host != endpoint_host && host != "127.0.0.1") {
        run_command << " -p " << quote(host + ":" + std::to_string(port) + ":" +
                                      std::to_string(port));
      }
    }
    if (read_only) {
      run_command
          << " -v " << quote(service_root + ".index-links:/naim/derived")
          << " -e "
          << quote("NAIM_KNOWLEDGE_INDEX_LINKS_PATH=/naim/derived/index-links");
    }
    run_command
        << " -v "
        << quote(service_root + ":/naim/knowledge" + (read_only ? ":ro" : ""))
        << " -v "
        << quote(service_token_file +
                 ":/run/secrets/naim-knowledge-service-token:ro")
        << " -e "
        << quote(
               "NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE=/run/secrets/"
               "naim-knowledge-service-token")
        << " -e " << quote("NAIM_KNOWLEDGE_SERVICE_ID=" + service_id) << " -e "
        << quote("NAIM_NODE_NAME=" + node_name) << " -e "
        << quote("NAIM_KNOWLEDGE_LISTEN_HOST=0.0.0.0") << " -e "
        << quote("NAIM_KNOWLEDGE_PORT=" + std::to_string(port)) << " -e "
        << quote("NAIM_KNOWLEDGE_STORE_PATH=/naim/knowledge/store") << " -e "
        << quote("NAIM_KNOWLEDGE_STATUS_PATH=" +
                 std::string(read_only
                                 ? "/tmp/naim-knowledge-archive-status.json"
                                 : "/naim/knowledge/runtime-status.json"))
        << " -e "
        << quote(std::string("NAIM_KNOWLEDGE_READ_ONLY=") +
                 (read_only ? "1" : "0"))
        << " -e "
        << quote("NAIM_KNOWLEDGE_ROCKSDB_MAX_OPEN_FILES=" +
                 rocksdb_max_open_files)
        << " -e " << quote("MALLOC_ARENA_MAX=" + effective_malloc_arena_max)
        << " -e "
        << quote("MALLOC_TRIM_THRESHOLD_=" +
                 effective_malloc_trim_threshold_bytes)
        << " " << quote(image);
    return run_command.str();
  }

 private:
  static std::string BoundedDecimal(
      const std::string& value,
      const std::string& name,
      unsigned long long minimum,
      unsigned long long maximum) {
    if (value.empty()) {
      throw std::runtime_error(name + " must be a positive decimal value");
    }
    unsigned long long parsed = 0;
    for (const char character : value) {
      if (character < '0' || character > '9') {
        throw std::runtime_error(name + " must be a positive decimal value");
      }
      const unsigned long long digit =
          static_cast<unsigned long long>(character - '0');
      if (parsed > (maximum - digit) / 10ULL) {
        throw std::runtime_error(name + " is outside the supported range");
      }
      parsed = parsed * 10ULL + digit;
    }
    if (parsed < minimum || parsed > maximum) {
      throw std::runtime_error(name + " is outside the supported range");
    }
    return value;
  }
};

}  // namespace naim::hostd
