#include "naim/control/interaction/interaction_dispatch_registry.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/http/controller_http_transport.h"
#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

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
  const auto add_cpu = [&](const std::string& node) {
    if (!node.empty() && EffectiveNodeGpuBackend(state.inference, node) == "cpu") {
      resources.insert("cpu:" + node);
    }
  };
  for (const auto& instance : state.instances) {
    if (IsModelInfer(instance)) add_cpu(instance.node_name);
  }
  if (resources.empty()) add_cpu(state.inference.primary_infer_node);
  return {resources.begin(), resources.end()};
}

using ReplicaDevices = std::map<std::string, std::vector<std::string>>;

ReplicaDevices ModelReplicas(const DesiredState& state) {
  if (state.inference.runtime_engine != "llama.cpp" || !state.protected_plane ||
      !state.inference.enable_prefix_caching)
    return {};
  if (std::any_of(state.worker_group.members.begin(), state.worker_group.members.end(),
                  [](const auto& worker) { return worker.enabled && worker.infer_instance_name.empty(); }))
    return {};
  const auto gateway = std::find_if(
      state.instances.begin(), state.instances.end(), [](const auto& instance) {
        return instance.role == InstanceRole::Infer &&
               instance.environment.contains("NAIM_REPLICA_UPSTREAMS");
      });
  if (gateway == state.instances.end()) return {};

  ReplicaDevices replicas;
  std::istringstream upstreams(gateway->environment.at("NAIM_REPLICA_UPSTREAMS"));
  for (std::string url; std::getline(upstreams, url, ',');) {
    std::string name;
    try {
      name = ParseControllerEndpointTarget(url).host;
    } catch (const std::exception&) {
      return {};
    }
    const auto replica = std::find_if(
        state.instances.begin(), state.instances.end(), [&](const auto& instance) {
          return IsModelInfer(instance) && instance.name == name;
        });
    if (replica == state.instances.end() || replica->node_name.empty()) return {};
    std::set<std::string> devices;
    if (EffectiveNodeGpuBackend(state.inference, replica->node_name) == "cpu") {
      devices.insert("cpu:" + replica->node_name);
    } else {
      if (replica->gpu_device && !replica->gpu_device->empty())
        devices.insert("gpu:" + replica->node_name + ":" + *replica->gpu_device);
      bool linked_worker = false;
      for (const auto& worker : state.worker_group.members) {
        if (!worker.enabled || worker.infer_instance_name != name) continue;
        linked_worker = true;
        if (worker.node_name != replica->node_name || worker.gpu_device.empty()) return {};
        if (state.runtime_gpu_nodes.empty()) {
          devices.insert("gpu:" + worker.node_name + ":" + worker.gpu_device);
          continue;
        }
        const auto device = std::find_if(
            state.runtime_gpu_nodes.begin(), state.runtime_gpu_nodes.end(),
            [&](const auto& item) { return item.enabled && item.name == worker.name; });
        if (device == state.runtime_gpu_nodes.end() || device->node_name != replica->node_name ||
            device->gpu_device.empty())
          return {};
        devices.insert("gpu:" + device->node_name + ":" + device->gpu_device);
      }
      if (!state.runtime_gpu_nodes.empty() && !linked_worker) return {};
    }
    if (devices.empty() ||
        !replicas.emplace(name, std::vector<std::string>(devices.begin(), devices.end())).second)
      return {};
  }
  return replicas.size() > 1 ? replicas : ReplicaDevices{};
}

std::string_view Setting(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

const std::string& PausePlane(const DesiredState& state) {
  return state.parent_plane.empty() ? state.plane_name : state.parent_plane;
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
  return ConfigureLane(state.plane_name, mode, capacity, ModelResources(state),
                       PausePlane(state));
}

bool InteractionDispatchRegistry::ReplicaReservationsEnabled() {
  const auto mode = Setting("NAIM_ADAPTIVE_DISPATCH");
  return mode == "shadow" || mode == "enforce";
}

std::string InteractionDispatchRegistry::ReserveReplica(
    const std::shared_ptr<InteractionDispatchQueue::Permit>& permit,
    const DesiredState& state, const std::string& db_path, int generation,
    std::chrono::steady_clock::time_point deadline, std::string* excluded) {
  if (excluded) excluded->clear();
  const auto now = std::chrono::steady_clock::now();
  const auto mode = Setting("NAIM_ADAPTIVE_DISPATCH");
  if (!permit || db_path.empty() || generation <= 0 || deadline <= now ||
      (mode != "shadow" && mode != "enforce"))
    return {};
  auto replicas = ModelReplicas(state);
  if (replicas.empty()) return {};
  // The granted permit holds all candidate devices until bind. An idle-only
  // job can finish during prepare, but a new one cannot take a reserved device.
  const auto blocked = permit->ReplicasWithIdleWork(replicas);
  for (const auto& replica : blocked) replicas.erase(replica);
  const auto secret = RandomTokenBase64(32);
  if (secret.empty()) return {};
  const auto capability = ComputeSha256Hex(secret);
  std::lock_guard lock(reservations_mutex_);
  std::erase_if(reservations_, [&](const auto& entry) {
    return entry.second.expires <= now || entry.second.permit.expired();
  });
  if (reservations_.size() >= 4096 ||
      !reservations_.emplace(capability, ReplicaReservation{
          permit, state.plane_name, db_path, generation, mode != "enforce",
          deadline, std::move(replicas)}).second)
    return {};
  if (excluded && !blocked.empty()) *excluded = nlohmann::json(blocked).dump();
  return mode == "shadow" ? std::string(naim::kDispatchShadowPrefix) + capability
                          : capability;
}

int InteractionDispatchRegistry::BindReplica(const std::string& capability,
                                             const std::string& plane,
                                             const std::string& db_path,
                                             const std::string& replica) {
  if (!IsDispatchReservation(capability)) return 401;
  std::unique_lock lock(reservations_mutex_);
  const auto found = reservations_.find(capability);
  if (found == reservations_.end() || found->second.plane != plane ||
      found->second.db_path != db_path)
    return 401;
  const auto& reservation = found->second;
  const auto permit = reservation.permit.lock();
  if (!permit || reservation.expires <= std::chrono::steady_clock::now()) return 409;
  const auto devices = reservation.replicas.find(replica);
  if (devices == reservation.replicas.end()) return 409;
  const int generation = reservation.generation;
  const bool observe = reservation.observe;
  const auto placement = devices->second;
  const auto expires = reservation.expires;
  lock.unlock();

  const ControllerStore store(db_path);
  const auto current = [&] {
    const auto record = store.LoadPlane(plane);
    return record && record->state == "running" && record->generation == generation &&
           record->applied_generation == generation &&
           expires > std::chrono::steady_clock::now();
  };
  // Repeat after the in-process update so a concurrent desired-state change
  // during the lock acquisition cannot authorize the stale route.
  const bool accepted = current() && permit->BindReplica(replica, placement, observe) && current();
  std::clog << "[naim-dispatch] replica bind plane=" + plane +
      " generation=" + std::to_string(generation) + " replica=" + replica +
      " devices=" + std::to_string(placement.size()) + " shadow=" + std::to_string(observe) +
      " accepted=" + std::to_string(accepted) + '\n';
  return accepted ? 204 : 409;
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
    const auto idle_scope = Setting("NAIM_DISPATCH_IDLE_SCOPE");
    const auto mode = Setting("NAIM_ADAPTIVE_DISPATCH");
    const bool plane_wide_idle = idle_scope == "plane" ||
        (idle_scope != "device" && (mode == "shadow" || mode == "enforce"));
    return ConfigureLane(state.plane_name + "/apps/" + name,
                         disabled ? InteractionDispatchMode::Off
                                  : InteractionDispatchMode::InteractivePriority,
                         1, std::move(devices), PausePlane(state), plane_wide_idle);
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
                       1, std::move(resources), PausePlane(state));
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
    std::vector<std::string> resources, const std::string& plane,
    bool plane_wide_idle) {
  std::lock_guard lock(mutex_);
  const auto existing = queues_.find(key);
  if (existing != queues_.end()) {
    // Keep active permits and waiting requests across changes to the plane.
    existing->second->Configure(mode, capacity, std::move(resources), plane, plane_wide_idle);
    return mode == InteractionDispatchMode::Off ? nullptr : existing->second;
  }
  auto queue =
      std::make_shared<InteractionDispatchQueue>(mode, capacity, domain_);
  queue->Configure(mode, capacity, std::move(resources), plane, plane_wide_idle);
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
