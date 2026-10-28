#pragma once

#include <array>
#include <cerrno>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "naim/runtime/infer_runtime_config.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"

namespace naim::hostd {

// This limit applies only to the local status metadata contract, not to model
// prompts, task files, audio, or generation. Invalid status stays unavailable.
inline constexpr std::size_t kModelStatusMaxBytes = 1024 * 1024;

inline std::optional<RuntimeStatus> LoadModelRuntimeStatus(const std::filesystem::path& path) {
#if defined(__linux__)
  struct Descriptor {
    int value;
    explicit Descriptor(int descriptor) : value(descriptor) {}
    ~Descriptor() { if (value >= 0) ::close(value); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
  };
  if (!path.is_absolute() || path.filename().empty()) return std::nullopt;
  Descriptor directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (directory.value < 0) return std::nullopt;
  for (const auto& part : path.parent_path().relative_path()) {
    if (part == "." || part == "..") return std::nullopt;
    Descriptor child(::openat(directory.value, part.c_str(),
        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (child.value < 0) return std::nullopt;
    std::swap(directory.value, child.value);
  }
  Descriptor file(::openat(directory.value, path.filename().c_str(),
      O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat state{};
  if (file.value < 0 || ::fstat(file.value, &state) != 0 || !S_ISREG(state.st_mode) ||
      (state.st_uid != 0 && state.st_uid != 10004) || state.st_nlink != 1 ||
      state.st_size < 0 || static_cast<std::uint64_t>(state.st_size) > kModelStatusMaxBytes)
    return std::nullopt;
  std::string body;
  std::array<char, 8192> buffer{};
  while (body.size() <= kModelStatusMaxBytes) {
    const auto count = ::read(file.value, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) return std::nullopt;
    if (count == 0) break;
    body.append(buffer.data(), static_cast<std::size_t>(count));
  }
  if (body.size() > kModelStatusMaxBytes) return std::nullopt;
  try {
    return RuntimeStatusJsonCodec{}.Deserialize(body);
  } catch (const std::exception&) {
    return std::nullopt;
  }
#else
  (void)path;
  return std::nullopt;
#endif
}

// Writable model status is observation, never endpoint or provisioning authority.
inline RuntimeStatus AdmitModelRuntimeStatus(
    RuntimeStatus status, const DesiredState& state, const InstanceSpec& instance) {
  if (instance.role != InstanceRole::Infer && instance.role != InstanceRole::Worker) {
    return status;
  }
  status.plane_name = state.plane_name;
  status.instance_name = instance.name;
  status.instance_role = instance.role == InstanceRole::Infer ? "infer" : "worker";
  status.node_name = instance.node_name;
  status.primary_infer_node = state.inference.primary_infer_node;
  status.control_root = state.control_root;
  status.controller_url.clear();
  status.rpc_endpoint.clear();
  status.upstream_models_url.clear();
  status.inference_health_url.clear();
  status.gateway_health_url.clear();
  status.gateway_listen.clear();
  status.supervisor_pid = 0;
  status.runtime_pid = 0;
  status.engine_pid = 0;
  status.model_path.clear();
  status.cached_local_model_path.clear();
  status.aliases.clear();
  status.active_model_id.clear();
  status.active_served_model_name.clear();
  status.gpu_device = instance.gpu_device.value_or("");
  if (state.bootstrap_model.has_value()) {
    status.active_model_id = state.bootstrap_model->model_id;
    status.active_served_model_name =
        state.bootstrap_model->served_model_name.value_or(status.active_model_id);
    status.model_path = state.bootstrap_model->local_path.value_or("");
    status.cached_local_model_path = status.model_path;
    status.aliases = {status.active_model_id};
  }
  if (instance.role == InstanceRole::Infer) {
    const auto config = nlohmann::json::parse(
        RenderInferRuntimeConfigJsonForInstance(state, instance.name));
    const auto api = "http://127.0.0.1:" +
        std::to_string(config.at("inference").at("api_port").get<int>());
    const auto gateway = "http://127.0.0.1:" +
        std::to_string(config.at("gateway").at("listen_port").get<int>());
    status.inference_health_url = api + "/health";
    status.upstream_models_url = api + "/v1/models";
    status.gateway_health_url = gateway + "/health";
    status.gateway_listen = gateway;
  } else if (const auto found = instance.environment.find("NAIM_WORKER_RPC_ENDPOINT");
             found != instance.environment.end()) {
    status.rpc_endpoint = found->second;
  }
  return status;
}

}  // namespace naim::hostd
