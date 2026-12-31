#include "naim/control/interaction/interaction_dispatch_registry.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace naim::controller {

namespace {

bool IsModelInfer(const InstanceSpec& instance) {
  if (instance.role != InstanceRole::Infer) {
    return false;
  }
  const auto subrole = instance.labels.find("naim.subrole");
  if (subrole != instance.labels.end()) {
    return subrole->second != "aggregator";
  }
  const auto env_subrole = instance.environment.find("NAIM_INSTANCE_SUBROLE");
  return env_subrole == instance.environment.end() || env_subrole->second != "aggregator";
}

int DefaultCapacity(const DesiredState& state) {
  constexpr int max_capacity = InteractionDispatchQueue::kMaxCapacity;
  const int slots = std::clamp(state.inference.max_num_seqs, 1, max_capacity);
  if (state.inference.runtime_engine != "llama.cpp") {
    return slots;
  }
  // The llama.cpp gateway routes requests and does not provide model slots.
  const std::ptrdiff_t model_instances =
      std::count_if(state.instances.begin(), state.instances.end(), IsModelInfer);
  const int replicas = static_cast<int>(
      std::clamp<std::ptrdiff_t>(model_instances, 1, max_capacity));
  return std::min(max_capacity, slots * replicas);
}

std::vector<std::string> ModelResources(const DesiredState& state) {
  std::set<std::string> resources;
  const auto add_gpu = [&](const std::string& node, const std::string& device) {
    if (!node.empty() && !device.empty() &&
        EffectiveNodeGpuBackend(state.inference, node) != "cpu") {
      resources.insert("gpu:" + node + ":" + device);
    }
  };
  // Workers own the GPU assignment even when the infer process serves tokens.
  if (!state.runtime_gpu_nodes.empty()) {
    for (const auto& worker : state.runtime_gpu_nodes) {
      if (worker.enabled) {
        add_gpu(worker.node_name, worker.gpu_device);
      }
    }
  } else {
    for (const auto& member : state.worker_group.members) {
      if (member.enabled) {
        add_gpu(member.node_name, member.gpu_device);
      }
    }
  }
  for (const auto& instance : state.instances) {
    const bool worker_fallback = state.runtime_gpu_nodes.empty() &&
                                 instance.role == InstanceRole::Worker;
    if ((worker_fallback || IsModelInfer(instance)) && instance.gpu_device) {
      add_gpu(instance.node_name, *instance.gpu_device);
    }
  }
  if (resources.empty()) {
    const auto add_cpu = [&](const std::string& node) {
      if (!node.empty() && EffectiveNodeGpuBackend(state.inference, node) == "cpu") {
        resources.insert("cpu:" + node);
      }
    };
    for (const auto& instance : state.instances) {
      if (IsModelInfer(instance)) {
        add_cpu(instance.node_name);
      }
    }
    if (resources.empty()) {
      add_cpu(state.inference.primary_infer_node);
    }
  }
  return {resources.begin(), resources.end()};
}

}  // namespace

InteractionDispatchRegistry& InteractionDispatchRegistry::Instance() {
  static InteractionDispatchRegistry registry;
  return registry;
}

InteractionDispatchMode InteractionDispatchRegistry::ParseMode(const std::string& mode) {
  if (mode == "fifo") {
    return InteractionDispatchMode::Fifo;
  }
  if (mode == "interactive_priority") {
    return InteractionDispatchMode::InteractivePriority;
  }
  return InteractionDispatchMode::Off;
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::ForPlane(
    const naim::DesiredState& state) {
  const auto* dispatch = state.interaction.has_value() && state.interaction->dispatch.has_value()
                             ? &*state.interaction->dispatch
                             : nullptr;
  const auto mode = dispatch ? ParseMode(dispatch->mode)
                             : InteractionDispatchMode::InteractivePriority;
  const int capacity = dispatch ? dispatch->active_generations : DefaultCapacity(state);
  return ConfigureLane(state.plane_name, mode, capacity, ModelResources(state));
}

bool InteractionDispatchRegistry::IsModelApp(const std::string& method,
                                               const std::string& path) {
  if (method != "POST") return false;
  std::string_view endpoint(path);
  if (endpoint.starts_with('/')) endpoint.remove_prefix(1);
  return endpoint == "v1/chat/completions" || endpoint == "v1/completions" ||
         endpoint == "v1/embeddings" || endpoint == "v1/rerank" ||
         endpoint == "v1/responses" || endpoint == "v1/audio/transcriptions" ||
         endpoint == "v1/audio/speech" || IsImageGeneration(method, path);
}

bool InteractionDispatchRegistry::IsImageGeneration(const std::string& method,
                                                     const std::string& path) {
  return method == "POST" &&
         (path == "v1/images/generations" || path == "/v1/images/generations");
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::ForImageApp(
    const DesiredState& state, const std::string& name) {
  for (const auto& app : state.instances) {
    if (app.role != InstanceRole::App) continue;
    const auto id = app.environment.find("NAIM_APP_NAME");
    if (id == app.environment.end() || id->second != name) continue;
    std::vector<std::string> devices;
    if (!app.node_name.empty()) {
      if (app.gpu_device && !app.gpu_device->empty()) {
        devices.push_back("gpu:" + app.node_name + ":" + *app.gpu_device);
      } else {
        devices.push_back("cpu:" + app.node_name);
      }
    }
    const bool disabled = state.interaction && state.interaction->dispatch &&
                          state.interaction->dispatch->mode == "off";
    return ConfigureLane(state.plane_name + "/apps/" + name,
                         disabled ? InteractionDispatchMode::Off
                                  : InteractionDispatchMode::InteractivePriority,
                         1, std::move(devices));
  }
  return nullptr;
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::ForVoice(
    const DesiredState& state, InstanceRole role) {
  if (role != InstanceRole::VoiceModule && role != InstanceRole::VoiceMaker) {
    return nullptr;
  }
  const auto instance = std::find_if(
      state.instances.begin(), state.instances.end(),
      [&](const InstanceSpec& item) { return item.role == role; });
  if (instance == state.instances.end()) {
    return nullptr;
  }
  std::vector<std::string> resources;
  if (!instance->node_name.empty()) {
    if (instance->gpu_device && !instance->gpu_device->empty()) {
      resources.push_back("gpu:" + instance->node_name + ":" + *instance->gpu_device);
    } else {
      resources.push_back("cpu:" + instance->node_name);
    }
  }
  const char* lane = role == InstanceRole::VoiceModule ? "/voice-listener" : "/voice-maker";
  const bool disabled = state.interaction && state.interaction->dispatch &&
                        state.interaction->dispatch->mode == "off";
  return ConfigureLane(state.plane_name + lane,
                       disabled ? InteractionDispatchMode::Off
                                : InteractionDispatchMode::InteractivePriority,
                       1, std::move(resources));
}

bool InteractionDispatchRegistry::IsVoiceWork(InstanceRole role, const std::string& method,
                                               const std::string& path) {
  if (method != "POST") {
    return false;
  }
  std::string_view endpoint(path);
  if (endpoint.starts_with('/')) {
    endpoint.remove_prefix(1);
  }
  if (role == InstanceRole::VoiceModule) {
    return endpoint == "transcribe" || endpoint == "transcribe/pcm" ||
           endpoint == "v1/transcribe" || endpoint == "v1/transcribe/pcm" ||
           endpoint == "api/asr/transcribe";
  }
  if (role == InstanceRole::VoiceMaker) {
    return endpoint == "synthesize" || endpoint == "audio/speech" ||
           endpoint == "v1/audio/speech" || endpoint == "audio/alignment" ||
           endpoint == "v1/audio/alignment" || endpoint == "audio/voices" ||
           endpoint == "v1/audio/voices";
  }
  return false;
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::ConfigureLane(
    const std::string& key, InteractionDispatchMode mode, int capacity,
    std::vector<std::string> resources) {
  std::lock_guard lock(mutex_);
  const auto existing = queues_.find(key);
  if (existing != queues_.end()) {
    // Keep active permits and waiting requests across changes to the plane.
    existing->second->Configure(mode, capacity, std::move(resources));
    return mode == InteractionDispatchMode::Off ? nullptr : existing->second;
  }
  auto queue =
      std::make_shared<InteractionDispatchQueue>(mode, capacity, domain_, std::move(resources));
  queues_.emplace(key, queue);
  return mode == InteractionDispatchMode::Off ? nullptr : queue;
}

bool InteractionDispatchRegistry::IsDisabled(const std::string& plane_name) const {
  std::lock_guard lock(mutex_);
  const auto found = queues_.find(plane_name);
  return found != queues_.end() && found->second->mode() == InteractionDispatchMode::Off;
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::Find(
    const std::string& plane_name) const {
  std::lock_guard lock(mutex_);
  const auto found = queues_.find(plane_name);
  if (found == queues_.end() || found->second->mode() == InteractionDispatchMode::Off) {
    return nullptr;
  }
  return found->second;
}

}  // namespace naim::controller
