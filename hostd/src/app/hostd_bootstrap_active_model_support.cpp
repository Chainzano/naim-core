#include "naim/host/app/hostd_bootstrap_active_model_support.h"

#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/state_json.h"

namespace naim::hostd {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::string_view kTurboQuantDefaultCacheTypeK = "turbo4";
constexpr std::string_view kTurboQuantDefaultCacheTypeV = "turbo4";

bool IsVllmTurboQuantKvCacheDtype(const std::string& value) {
  return value == "turboquant_3bit_nc" || value == "turboquant_4bit_nc" ||
         value == "turboquant_k3v4_nc" || value == "turboquant_k8v4";
}

}  // namespace

HostdBootstrapActiveModelSupport::HostdBootstrapActiveModelSupport(
    const HostdBootstrapModelArtifactSupport& artifact_support)
    : artifact_support_(artifact_support),
      local_state_path_support_(),
      local_state_repository_(local_state_path_support_) {}

void HostdBootstrapActiveModelSupport::ClearPreparedModelSeed(
    const DesiredState& state, const std::string& node_name) const {
  std::lock_guard lock(prepared_mutex_);
  prepared_seeds_.erase(state.plane_name + "/" + node_name);
}

std::optional<std::string> HostdBootstrapActiveModelSupport::PreparedModelSeed(
    const DesiredState& state, const std::string& node_name) const {
  const auto fingerprint = SerializeDesiredStateJson(state);
  std::lock_guard lock(prepared_mutex_);
  const auto found = prepared_seeds_.find(state.plane_name + "/" + node_name);
  if (found == prepared_seeds_.end() || found->second.first != fingerprint) return std::nullopt;
  return found->second.second;
}

std::string HostdBootstrapActiveModelSupport::BootstrapRuntimeModelPath(
    const naim::DesiredState& state,
    const std::string& target_host_path) const {
  const std::string node_name =
      local_state_repository_.RequireSingleNodeName(state);
  const naim::DiskSpec& shared_disk =
      artifact_support_.RequirePlaneSharedDiskForNode(state, node_name);
  const fs::path target_path(target_host_path);
  const fs::path shared_root(shared_disk.host_path);
  std::string relative = target_path.lexically_relative(shared_root).generic_string();
  if (relative.empty() || relative == ".") {
    relative = target_path.filename().string();
  }
  return (fs::path(shared_disk.container_path) / relative).generic_string();
}

void HostdBootstrapActiveModelSupport::PrepareBootstrapActiveModel(
    const naim::DesiredState& state,
    const std::string& node_name,
    const std::string& target_host_path,
    const std::optional<std::string>& runtime_model_path_override) const {
  const auto& bootstrap_model = *state.bootstrap_model;
  // In reference mode a node that is not the source node runs the copy in its
  // plane-shared disk. The planner mounts that copy at local_path
  // (BuildDirectModelCacheVolume), so the runtime reads it at local_path.
  const bool copy_of_reference =
      (state.inference.runtime_engine == "llama.cpp" ||
       state.inference.runtime_engine == "vllm") &&
      bootstrap_model.materialization_mode == "reference" &&
      bootstrap_model.local_path.has_value() &&
      fs::path(*bootstrap_model.local_path).is_absolute() &&
      bootstrap_model.source_node_name.has_value() &&
      !bootstrap_model.source_node_name->empty() &&
      *bootstrap_model.source_node_name != node_name &&
      fs::path(target_host_path).filename() ==
          (bootstrap_model.target_filename.has_value() && !bootstrap_model.target_filename->empty()
               ? fs::path(*bootstrap_model.target_filename)
               : fs::path(*bootstrap_model.local_path).filename());
  const std::string runtime_model_path =
      runtime_model_path_override.has_value() ? *runtime_model_path_override
      : copy_of_reference                     ? *bootstrap_model.local_path
                                              : BootstrapRuntimeModelPath(state, target_host_path);
  std::vector<std::string> llama_args;
  std::optional<std::string> active_cache_type_k;
  std::optional<std::string> active_cache_type_v;
  const bool llama_turboquant =
      state.inference.runtime_engine == "llama.cpp" && state.turboquant.has_value() &&
      state.turboquant->enabled;
  if (llama_turboquant) {
    active_cache_type_k = state.turboquant->cache_type_k.value_or(
        std::string(kTurboQuantDefaultCacheTypeK));
    active_cache_type_v = state.turboquant->cache_type_v.value_or(
        std::string(kTurboQuantDefaultCacheTypeV));
    llama_args.insert(llama_args.end(), {
        "--cache-type-k",
        *active_cache_type_k,
        "--cache-type-v",
        *active_cache_type_v,
    });
  } else if (state.inference.runtime_engine == "vllm" &&
             state.turboquant.has_value() && state.turboquant->enabled &&
             IsVllmTurboQuantKvCacheDtype(state.inference.kv_cache_dtype)) {
    active_cache_type_k = state.inference.kv_cache_dtype;
    active_cache_type_v = state.inference.kv_cache_dtype;
  }
  if (state.interaction.has_value() && !state.interaction->thinking_enabled) {
    llama_args.insert(llama_args.end(), {"--reasoning", "off"});
  }
  json payload{
      {"version", 1},
      {"plane_name", state.plane_name},
      {"model_id", bootstrap_model.model_id},
      {"source_model_id", bootstrap_model.model_id},
      {"served_model_name",
       bootstrap_model.served_model_name.has_value()
           ? *bootstrap_model.served_model_name
           : bootstrap_model.model_id},
      {"local_model_path", target_host_path},
      {"cached_local_model_path", target_host_path},
      {"cached_runtime_model_path", runtime_model_path},
      {"runtime_model_path", runtime_model_path},
  };
  if (!llama_args.empty()) {
    payload["llama_args"] = llama_args;
  }
  if (state.turboquant.has_value() && state.turboquant->enabled) {
    payload["turboquant_enabled"] = true;
    if (active_cache_type_k.has_value()) {
      payload["active_cache_type_k"] = *active_cache_type_k;
    }
    if (active_cache_type_v.has_value()) {
      payload["active_cache_type_v"] = *active_cache_type_v;
    }
  }
  const auto contents = payload.dump(2);
  // Do not open a legacy shared path. Model startup uses the exact builder
  // output, bound to the admitted state and node, through the private helper.
  std::lock_guard lock(prepared_mutex_);
  prepared_seeds_[state.plane_name + "/" + node_name] = {SerializeDesiredStateJson(state), contents};
}

}  // namespace naim::hostd
