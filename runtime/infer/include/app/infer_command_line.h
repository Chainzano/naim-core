#pragma once

#include <string>

namespace naim::infer {

struct InferCommandLineOptions {
  std::string command;
  std::string config_path;
  std::string profiles_path;
  std::string profile = "generic";
  std::string checks = "config,topology,filesystem,tools,gateway";
  std::string alias;
  std::string source_model_id;
  std::string local_model_path;
  std::string runtime_model_path;
  std::string model_id;
  std::string served_model_name;
  std::string backend = "auto";
  std::string output_dir;
  std::string batch_sizes;
  int tp = 1;
  int pp = 1;
  int warmup = 0;
  int iterations = 0;
  double gpu_memory_utilization = 0.9;
  bool apply = false;
  std::string probe_url;
  // plane-link <in|out> --listen-port <port> --target <host>:<port>
  std::string plane_link_mode;
  int listen_port = 0;
  std::string target;
};

class InferCommandLine final {
 public:
  InferCommandLineOptions Parse(int argc, char** argv) const;
  void PrintUsage() const;

 private:
  std::string DefaultConfigPath() const;
  std::string DefaultProfilesPath() const;
};

}  // namespace naim::infer
