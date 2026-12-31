#pragma once

#include <string>

namespace naim::worker {

struct WorkerConfig {
  std::string plane_name;
  std::string job_plane_name;
  bool job_plane_self_test = false;
  std::string instance_name;
  std::string instance_role = "worker";
  std::string node_name;
  std::string control_root;
  std::string shared_disk_path;
  std::string private_disk_path;
  std::string status_path;
  std::string ready_path = "/tmp/naim-ready";
  std::string model_path;
  std::string model_alias;
  std::string llama_server_bin = "/runtime/bin/llama-server";
  int llama_http_port = 8080;
  std::string gpu_device;
  std::string boot_mode = "llama-idle";
  std::string distributed_backend = "local";
  int llama_ctx_size = 2048;
  int llama_threads = 2;
  int llama_gpu_layers = 99;
  int graceful_stop_timeout_sec = 15;
};

}  // namespace naim::worker
