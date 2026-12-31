#include "naim/runtime/worker/worker_config_loader.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

#include <cstdio>

namespace naim::worker {

WorkerConfig WorkerConfigLoader::Load() const {
  WorkerConfig config;
  config.plane_name = GetEnvOr("NAIM_PLANE_NAME", "unknown");
  config.instance_name = GetEnvOr("NAIM_INSTANCE_NAME", "worker");
  config.instance_role = GetEnvOr("NAIM_INSTANCE_ROLE", "worker");
  config.node_name = GetEnvOr("NAIM_NODE_NAME");
  config.control_root = GetEnvOr("NAIM_CONTROL_ROOT");
  config.shared_disk_path = GetEnvOr("NAIM_SHARED_DISK_PATH", "/naim/shared");
  config.private_disk_path = GetEnvOr("NAIM_PRIVATE_DISK_PATH", "/naim/private");
  config.status_path = GetEnvOr(
      "NAIM_WORKER_RUNTIME_STATUS_PATH",
      (std::filesystem::path(config.private_disk_path) / "worker-runtime-status.json").string());
  config.model_path = GetEnvOr("NAIM_WORKER_MODEL_PATH");
  config.gpu_device =
      GetEnvOr("NAIM_GPU_DEVICE", GetEnvOr("NAIM_WORKER_GPU_DEVICE", ""));
  if (config.gpu_device.empty()) {
    config.gpu_device = "";
  }
  config.boot_mode = GetEnvOr("NAIM_WORKER_BOOT_MODE", "llama-idle");
  config.distributed_backend = GetEnvOr("NAIM_DISTRIBUTED_BACKEND", "local");
  config.llama_ctx_size = GetEnvIntOr("NAIM_WORKER_CTX_SIZE", 2048);
  config.llama_threads = GetEnvIntOr("NAIM_WORKER_THREADS", 2);
  config.llama_gpu_layers = GetEnvIntOr("NAIM_LLAMA_GPU_LAYERS", 99);
  config.graceful_stop_timeout_sec =
      GetEnvIntOr("NAIM_WORKER_GRACEFUL_STOP_TIMEOUT_SEC", 15);
  if (config.boot_mode == "llama-local") {
    config.job_plane_name = GetEnvOr("NAIM_JOB_PLANE");
    if (!config.job_plane_name.empty()) {
      config.plane_name = config.job_plane_name;
      config.instance_name = "infer-" + config.job_plane_name;
      config.instance_role = "infer";
      config.node_name = "local-worker";
      config.job_plane_self_test = GetEnvOr("NAIM_WORKER_PLANE_SELF_TEST") == "1";
    }
    config.model_alias = GetEnvOr("NAIM_WORKER_MODEL_ALIAS");
    config.ready_path = GetEnvOr("NAIM_WORKER_READY_PATH", config.ready_path);
    config.llama_server_bin = GetEnvOr("NAIM_LLAMA_SERVER_BIN", config.llama_server_bin);
    config.llama_http_port = GetEnvIntOr("NAIM_WORKER_HTTP_PORT", config.llama_http_port);
  }
  return config;
}

std::string WorkerConfigLoader::GetEnvOr(const char* name, const std::string& fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || std::strlen(value) == 0) {
    return fallback;
  }
  return value;
}

int WorkerConfigLoader::GetEnvIntOr(const char* name, int fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || std::strlen(value) == 0) {
    return fallback;
  }
  return std::stoi(value);
}

}  // namespace naim::worker
