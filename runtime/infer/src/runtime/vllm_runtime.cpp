#include "runtime/vllm_runtime.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "runtime/infer_control_support.h"
#include "runtime/local_runtime.h"

namespace naim::infer {

namespace {

using control_support::LoadActiveModel;
using nlohmann::json;

bool CanConnectToPort(int port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  addrinfo *results = nullptr;
  if (getaddrinfo("127.0.0.1", std::to_string(port).c_str(), &hints,
                  &results) != 0) {
    return false;
  }
  bool connected = false;
  for (addrinfo *current = results; current != nullptr;
       current = current->ai_next) {
    const int fd =
        socket(current->ai_family, current->ai_socktype, current->ai_protocol);
    if (fd < 0) {
      continue;
    }
    const int rc = connect(fd, current->ai_addr, current->ai_addrlen);
    close(fd);
    if (rc == 0) {
      connected = true;
      break;
    }
  }
  freeaddrinfo(results);
  return connected;
}

std::optional<std::string> OptionalString(const json &value, const char *key) {
  if (!value.contains(key) || !value.at(key).is_string()) {
    return std::nullopt;
  }
  const std::string result = value.at(key).get<std::string>();
  return result.empty() ? std::nullopt : std::optional<std::string>(result);
}

std::filesystem::path ResolveCacheRoot(const RuntimeConfig &config) {
  if (!config.model_cache_dir.empty()) {
    return std::filesystem::path(config.model_cache_dir);
  }
  if (!config.models_root.empty()) {
    return std::filesystem::path(config.models_root) / "cache";
  }
  return std::filesystem::path("/tmp") / "naim-vllm-cache";
}

bool IsLocalModelRef(const std::string &model_ref) {
  if (model_ref.empty()) {
    return false;
  }
  return std::filesystem::exists(std::filesystem::path(model_ref));
}

void AppendArg(std::vector<std::string> *args, const std::string &key,
               const std::string &value) {
  if (args == nullptr || value.empty()) {
    return;
  }
  args->push_back(key);
  args->push_back(value);
}

void AppendFlag(std::vector<std::string> *args, const std::string &key,
                bool enabled) {
  if (args != nullptr && enabled) {
    args->push_back(key);
  }
}

std::string ShellJoin(const std::vector<std::string> &args) {
  std::string command;
  for (const auto &arg : args) {
    if (!command.empty()) {
      command.push_back(' ');
    }
    command += arg;
  }
  return command;
}

bool IsVllmTurboQuantKvCacheDtype(const std::string &value) {
  return value == "turboquant_3bit_nc" || value == "turboquant_4bit_nc" ||
         value == "turboquant_k3v4_nc" || value == "turboquant_k8v4";
}

} // namespace

VllmRuntime::VllmRuntime(const RuntimeConfig &config, std::string started_at,
                         InferSignalService &signal_service)
    : config_(config), started_at_(std::move(started_at)),
      signal_service_(signal_service) {}

int VllmRuntime::Run() {
  signal_service_.RegisterHandlers();

  const json active_model = LoadActiveModel(config_);
  if (active_model.empty()) {
    throw std::runtime_error("vllm backend requires an active model");
  }
  const std::filesystem::path cache_root = ResolveCacheRoot(config_);
  const std::string model_ref = ResolveModelRef();
  std::filesystem::create_directories(cache_root);

  const bool use_turboquant_kv_cache =
      IsVllmTurboQuantKvCacheDtype(config_.kv_cache_dtype);
  const bool use_fp8_scale_artifact =
      !use_turboquant_kv_cache && config_.vllm_fp8_scale_policy != "disabled" &&
      !config_.vllm_fp8_scale_artifact.empty();
  std::vector<std::string> args = {"python3"};
  if (use_fp8_scale_artifact) {
    args.push_back("/runtime/infer/vllm/naim_vllm_entrypoint.py");
  } else {
    args.push_back("-m");
    args.push_back("vllm.entrypoints.openai.api_server");
  }
  args.insert(args.end(),
              {
                  "--host",
                  "127.0.0.1",
                  "--port",
                  std::to_string(config_.llama_port),
                  "--model",
                  model_ref,
                  "--max-model-len",
                  std::to_string(std::max(1, config_.max_model_len)),
                  "--tensor-parallel-size",
                  std::to_string(std::max(1, config_.tensor_parallel_size)),
                  "--pipeline-parallel-size",
                  std::to_string(std::max(1, config_.pipeline_parallel_size)),
                  "--max-num-seqs",
                  std::to_string(std::max(1, config_.max_num_seqs)),
                  "--gpu-memory-utilization",
                  std::to_string(config_.gpu_memory_utilization),
              });
  if (config_.kv_cache_memory_bytes > 0) {
    AppendArg(&args, "--kv-cache-memory-bytes",
              std::to_string(config_.kv_cache_memory_bytes));
  }
  if (config_.distributed_backend == "mp" ||
      config_.distributed_backend == "ray") {
    AppendArg(&args, "--distributed-executor-backend",
              config_.distributed_backend);
  }
  if (config_.dtype != "auto") {
    AppendArg(&args, "--dtype", config_.dtype);
  }
  if (!config_.quantization.empty()) {
    AppendArg(&args, "--quantization", config_.quantization);
  }
  if (!config_.quantization_config.empty()) {
    AppendArg(&args, "--quantization-config", config_.quantization_config);
  }
  if (config_.kv_cache_dtype != "auto") {
    AppendArg(&args, "--kv-cache-dtype", config_.kv_cache_dtype);
  }
  if (!config_.reasoning_parser.empty()) {
    AppendArg(&args, "--reasoning-parser", config_.reasoning_parser);
  }
  if (!config_.tool_call_parser.empty()) {
    AppendArg(&args, "--tool-call-parser", config_.tool_call_parser);
  }
  AppendFlag(&args, "--enable-auto-tool-choice",
             config_.enable_auto_tool_choice);
  AppendFlag(&args, "--language-model-only", config_.language_model_only);
  AppendFlag(&args, "--calculate-kv-scales",
             config_.calculate_kv_scales && !use_fp8_scale_artifact &&
                 !use_turboquant_kv_cache);
  if (config_.moe_backend != "auto") {
    AppendArg(&args, "--moe-backend", config_.moe_backend);
  }
  if (config_.attention_backend != "auto") {
    AppendArg(&args, "--attention-backend", config_.attention_backend);
  }
  if (config_.gdn_prefill_backend != "auto") {
    AppendArg(&args, "--gdn-prefill-backend", config_.gdn_prefill_backend);
  }
  if (!config_.flashinfer_autotune) {
    args.push_back("--no-enable-flashinfer-autotune");
  }
  AppendFlag(&args, "--trust-remote-code", config_.trust_remote_code);
  AppendFlag(&args, "--enforce-eager", config_.enforce_eager);
  if (const auto served_model_name =
          OptionalString(active_model, "served_model_name");
      served_model_name.has_value()) {
    AppendArg(&args, "--served-model-name", *served_model_name);
  }

  const pid_t child = fork();
  if (child < 0) {
    throw std::runtime_error("failed to fork vLLM process");
  }
  if (child == 0) {
    setenv("XDG_CACHE_HOME", cache_root.string().c_str(), 1);
    if (!config_.vllm_tuned_config_folder.empty()) {
      setenv("VLLM_TUNED_CONFIG_FOLDER",
             config_.vllm_tuned_config_folder.c_str(), 1);
    }
    if (use_fp8_scale_artifact) {
      setenv("NAIM_VLLM_FP8_SCALE_ARTIFACT",
             config_.vllm_fp8_scale_artifact.c_str(), 1);
      setenv("NAIM_VLLM_FP8_SCALE_POLICY",
             config_.vllm_fp8_scale_policy.c_str(), 1);
      setenv("VLLM_ENABLE_V1_MULTIPROCESSING", "0", 1);
      const char *existing_python_path = std::getenv("PYTHONPATH");
      std::string python_path = "/runtime/infer/vllm";
      if (existing_python_path != nullptr && existing_python_path[0] != '\0') {
        python_path += ":";
        python_path += existing_python_path;
      }
      setenv("PYTHONPATH", python_path.c_str(), 1);
    }
    if (config_.flashinfer_sampler == "disabled") {
      setenv("VLLM_USE_FLASHINFER_SAMPLER", "0", 1);
    } else if (config_.flashinfer_sampler == "enabled") {
      setenv("VLLM_USE_FLASHINFER_SAMPLER", "1", 1);
    }
    std::cerr << "[naim-inferctl] launching vLLM: " << ShellJoin(args)
              << std::endl;
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (auto &arg : args) {
      argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    execvp(argv.front(), argv.data());
    std::perror("execvp vLLM");
    _exit(127);
  }
  child_pid_ = child;

  constexpr int kLocalStartupTimeoutSec = 900;
  if (!EnsureLocalServerReady(kLocalStartupTimeoutSec)) {
    StopServer();
    throw std::runtime_error("timed out waiting for vLLM on 127.0.0.1:" +
                             std::to_string(config_.llama_port));
  }

  LocalRuntime runtime(config_, "vllm", started_at_, nullptr, signal_service_,
                       false, UpstreamTarget{"127.0.0.1", config_.llama_port});
  const int runtime_rc = runtime.Run();
  StopServer();
  return runtime_rc;
}

std::string VllmRuntime::ResolveModelRef() const {
  const json active_model = LoadActiveModel(config_);
  const std::vector<std::string> candidates = {
      active_model.value("cached_runtime_model_path", std::string{}),
      active_model.value("runtime_model_path", std::string{}),
      active_model.value("cached_local_model_path", std::string{}),
      active_model.value("model_path", std::string{}),
  };
  std::string first_missing_path;
  for (const auto &candidate : candidates) {
    if (candidate.empty()) {
      continue;
    }
    if (IsLocalModelRef(candidate)) {
      return candidate;
    }
    if (first_missing_path.empty()) {
      first_missing_path = candidate;
    }
  }
  if (!first_missing_path.empty()) {
    throw std::runtime_error(
        "vllm backend requires a local model path prepared by NAIM model "
        "loading; path is missing: " +
        first_missing_path);
  }
  throw std::runtime_error("vllm backend requires a local model path prepared "
                           "by NAIM model loading");
}

bool VllmRuntime::EnsureLocalServerReady(int timeout_sec) const {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
  while (std::chrono::steady_clock::now() < deadline &&
         !signal_service_.StopRequested()) {
    if (CanConnectToPort(config_.llama_port)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  return false;
}

void VllmRuntime::StopServer() {
  if (!child_pid_.has_value()) {
    return;
  }
  kill(*child_pid_, SIGTERM);
  for (int attempt = 0; attempt < 20; ++attempt) {
    int status = 0;
    const pid_t result = waitpid(*child_pid_, &status, WNOHANG);
    if (result == *child_pid_) {
      child_pid_.reset();
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  kill(*child_pid_, SIGKILL);
  int status = 0;
  waitpid(*child_pid_, &status, 0);
  child_pid_.reset();
}

} // namespace naim::infer
