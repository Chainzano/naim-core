#include "naim/control/plane/desired_state_policy_service.h"

#include <algorithm>
#include <cmath>
#include <string_view>

#include "naim/state/desired_state_placement_resolver.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/state_json.h"
#include "naim/state/worker_group_topology.h"

namespace naim::controller {

void DesiredStatePolicyService::ApplyRegisteredHostExecutionModes(
    naim::ControllerStore& store,
    naim::DesiredState* desired_state) const {
  if (desired_state == nullptr) {
    return;
  }
  for (auto& node : desired_state->nodes) {
    if (const auto host = store.LoadRegisteredHost(node.name); host.has_value() &&
        !host->execution_mode.empty()) {
      node.execution_mode = naim::ParseHostExecutionMode(host->execution_mode);
    }
  }
}

std::string DesiredStatePolicyService::CurrentControllerPlatform() const {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

const naim::NodeInventory* DesiredStatePolicyService::FindPlaneNodeInventory(
    const naim::DesiredState& desired_state,
    const std::string& node_name) const {
  for (const auto& node : desired_state.nodes) {
    if (node.name == node_name) {
      return &node;
    }
  }
  return nullptr;
}

bool DesiredStatePolicyService::PlaneNodeUsesGpuRuntime(
    const naim::DesiredState& desired_state,
    const std::string& node_name) const {
  for (const auto& runtime_gpu_node : desired_state.runtime_gpu_nodes) {
    if (runtime_gpu_node.enabled && runtime_gpu_node.node_name == node_name) {
      return true;
    }
  }
  for (const auto& instance : desired_state.instances) {
    if (instance.node_name == node_name &&
        (instance.role == naim::InstanceRole::Worker ||
         (instance.gpu_device.has_value() && !instance.gpu_device->empty()))) {
      return true;
    }
  }
  if (const auto* node = FindPlaneNodeInventory(desired_state, node_name);
      node != nullptr && !node->gpu_devices.empty()) {
    return true;
  }
  return false;
}

std::optional<std::string>
DesiredStatePolicyService::DescribeUnsupportedControllerLocalRuntime(
    const naim::DesiredState& desired_state,
    const std::string& node_name) const {
  if (node_name != "local-hostd" && node_name != "controller-local") {
    return std::nullopt;
  }

  const std::string controller_platform = CurrentControllerPlatform();
  if (const auto* node = FindPlaneNodeInventory(desired_state, node_name);
      node != nullptr && !node->platform.empty() && node->platform != controller_platform) {
    return "Local host '" + node_name + "' is running on '" + controller_platform +
           "', but the plane targets platform '" + node->platform + "'";
  }

  if (controller_platform == "macos" &&
      PlaneNodeUsesGpuRuntime(desired_state, node_name)) {
    return "Local host '" + node_name +
           "' is running on macOS, but this plane requires Linux/NVIDIA GPU runtime";
  }

  return std::nullopt;
}

void DesiredStatePolicyService::ValidateNodeGpuBackends(
    naim::ControllerStore& store,
    const naim::DesiredState& desired_state) const {
  std::map<std::string, std::string> reported_backends;
  for (const auto& observation : store.LoadHostObservations()) {
    try {
      if (const auto telemetry = runtime_support_.ParseGpuTelemetry(observation);
          telemetry.has_value() && !telemetry->ReportedBackend().empty()) {
        reported_backends[observation.node_name] = telemetry->ReportedBackend();
      }
    } catch (const std::exception&) {
      // A host with unreadable telemetry is not checked.
    }
  }
  for (const auto& instance : desired_state.instances) {
    if ((instance.role != naim::InstanceRole::Worker &&
         instance.role != naim::InstanceRole::Infer) ||
        instance.node_name.empty()) {
      continue;
    }
    const auto reported = reported_backends.find(instance.node_name);
    const auto& expected =
        naim::EffectiveNodeGpuBackend(desired_state.inference, instance.node_name);
    // A CPU runtime runs on a hostd of any backend.
    if (reported == reported_backends.end() || expected == "cpu") {
      continue;
    }
    if (reported->second != expected) {
      throw naim::PlaneRequestRefused(
          "'" + instance.name + "' needs GPU backend '" + expected +
          "', but hostd on node '" + instance.node_name + "' runs '" +
          reported->second + "'; set runtime.gpu_backend_by_node." +
          instance.node_name);
    }
  }
}

void DesiredStatePolicyService::ValidateDesiredStateForControllerAdmission(
    naim::ControllerStore& store,
    const naim::DesiredState& desired_state) const {
  ValidateNodeGpuBackends(store, desired_state);
  if (desired_state.bootstrap_model.has_value() &&
      desired_state.bootstrap_model->materialization_mode == "prepare_on_worker") {
    const auto& bootstrap_model = *desired_state.bootstrap_model;
    const auto validate_storage_node = [&](const std::string& field_name,
                                           const std::string& node_name) {
      const auto host = store.LoadRegisteredHost(node_name);
      if (!host.has_value()) {
        throw naim::PlaneRequestRefused(
            "model.materialization." + field_name + " '" + node_name +
            "' is not registered in naim");
      }
      if (host->registration_state != "registered") {
        throw naim::PlaneRequestRefused(
            "model.materialization." + field_name + " '" + node_name +
            "' is not ready for model-library placement");
      }
      if (!(host->storage_role_enabled || host->derived_role == "storage" ||
            host->derived_role == "compute")) {
        throw naim::PlaneRequestRefused(
            "model.materialization." + field_name + " '" + node_name +
            "' must have storage_role_enabled or derived_role storage/compute");
      }
    };
    if (!bootstrap_model.source_node_name.has_value() ||
        bootstrap_model.source_node_name->empty()) {
      throw naim::PlaneRequestRefused(
          "prepare_on_worker requires model.materialization.source_node_name");
    }
    if (bootstrap_model.source_paths.empty()) {
      throw naim::PlaneRequestRefused(
          "prepare_on_worker requires model.materialization.source_paths");
    }
    validate_storage_node("source_node_name", *bootstrap_model.source_node_name);
    if (bootstrap_model.writeback_enabled) {
      validate_storage_node(
          "writeback.target_node_name",
          bootstrap_model.writeback_target_node_name.value_or(
              *bootstrap_model.source_node_name));
    }
  }
  const naim::DesiredStatePlacementResolver placement_resolver(desired_state);
  if (const auto execution_node_name = placement_resolver.ExecutionNodeName();
      execution_node_name.has_value()) {
    // Each plane node must be a registered, connected host. A node with a GPU
    // runtime (workers, a replica infer) must have the role compute; a node with only
    // plane services may also have the role storage.
    for (const auto& node : desired_state.nodes) {
      const bool gpu_node = PlaneNodeUsesGpuRuntime(desired_state, node.name);
      const bool worker_node = std::any_of(
          desired_state.instances.begin(), desired_state.instances.end(),
          [&](const naim::InstanceSpec& instance) {
            return instance.node_name == node.name &&
                   instance.role == naim::InstanceRole::Worker;
          });
      const std::string field = node.name == *execution_node_name ? "placement.execution_node"
                                : worker_node                       ? "placement.worker_nodes"
                                                                    : "placement.services";
      const auto host = store.LoadRegisteredHost(node.name);
      if (!host.has_value()) {
        throw naim::PlaneRequestRefused(
            field + " '" + node.name + "' is not registered in naim");
      }
      if (host->registration_state != "registered") {
        throw naim::PlaneRequestRefused(
            field + " '" + node.name + "' is not ready for plane placement");
      }
      if (host->session_state != "connected") {
        throw naim::PlaneRequestRefused(
            field + " '" + node.name + "' is not currently connected");
      }
      if (gpu_node && host->derived_role != "compute") {
        throw naim::PlaneRequestRefused(
            field + " '" + node.name + "' runs GPU services and must have derived_role=compute");
      }
      if (!gpu_node && host->derived_role != "compute" && host->derived_role != "storage" &&
          !host->storage_role_enabled) {
        throw naim::PlaneRequestRefused(
            field + " '" + node.name + "' must have derived_role=compute or storage");
      }
    }
  }
  for (const auto& node : desired_state.nodes) {
    if (const auto detail =
            DescribeUnsupportedControllerLocalRuntime(desired_state, node.name);
        detail.has_value()) {
      throw naim::PlaneRequestRefused(*detail);
    }
  }
}

bool DesiredStatePolicyService::NodeAllowsInstanceRole(
    naim::HostExecutionMode execution_mode,
    naim::InstanceRole role) const {
  // The single source of the rule is the free predicate in models.h; the
  // node-selection capability filter reads the same function.
  return naim::NodeAllowsInstanceRole(execution_mode, role);
}

void DesiredStatePolicyService::ValidateDesiredStateExecutionModes(
    const naim::DesiredState& desired_state) const {
  std::map<std::string, naim::HostExecutionMode> node_modes;
  for (const auto& node : desired_state.nodes) {
    node_modes[node.name] = node.execution_mode;
  }
  for (const auto& instance : desired_state.instances) {
    const auto node_it = node_modes.find(instance.node_name);
    if (node_it == node_modes.end()) {
      continue;
    }
    if (!NodeAllowsInstanceRole(node_it->second, instance.role)) {
      throw naim::PlaneRequestRefused(
          "instance '" + instance.name + "' role '" +
          naim::ToString(instance.role) + "' is not allowed on node '" +
          instance.node_name + "' execution_mode='" +
          naim::ToString(node_it->second) + "'");
    }
  }
}

std::string DesiredStatePolicyService::EffectiveWorkerSelectionPolicy(
    const naim::DesiredState& state) const {
  if (!state.worker_group.worker_selection_policy.empty()) {
    return state.worker_group.worker_selection_policy;
  }
  if (!state.inference.worker_selection_policy.empty()) {
    return state.inference.worker_selection_policy;
  }
  return "prefer-free-then-share";
}

int DesiredStatePolicyService::AutoPlacementPolicyRank(
    const std::string& policy,
    const AutoPlacementDecision& candidate) const {
  if (policy == "prefer-free-then-share") {
    return candidate.idle_target ? 0 : 1;
  }
  return candidate.idle_target ? 0 : 1;
}

int DesiredStatePolicyService::ScoreAutoPlacementCandidate(
    const naim::NodeInventory& node,
    const std::string& gpu_device,
    const PlacementUsage& usage,
    const naim::InferenceRuntimeSettings& inference,
    int observed_free_vram_mb,
    int observed_utilization_pct,
    const std::optional<std::string>& preferred_node_name,
    const std::optional<std::string>& preferred_gpu_device) const {
  int score = 0;
  if (usage.allocated_fraction <= 1e-9) {
    score += 60;
  }
  if (node.name == inference.primary_infer_node) {
    score += 10;
  }
  if (preferred_node_name.has_value() && node.name == *preferred_node_name) {
    score += 20;
  }
  if (preferred_gpu_device.has_value() && gpu_device == *preferred_gpu_device) {
    score += 10;
  }
  score += static_cast<int>((1.0 - usage.allocated_fraction) * 20.0);
  if (observed_free_vram_mb >= 0) {
    score += std::max(0, observed_free_vram_mb) / 1024;
  } else {
    const auto memory_it = node.gpu_memory_mb.find(gpu_device);
    if (memory_it != node.gpu_memory_mb.end()) {
      score += std::max(0, memory_it->second - usage.allocated_memory_mb) / 1024;
    }
  }
  if (observed_utilization_pct >= 0) {
    score += std::max(0, 100 - observed_utilization_pct) / 5;
  }
  return score;
}

bool DesiredStatePolicyService::HybridGpuAlreadyAssigned(
    const naim::DesiredState& desired_state,
    const naim::InstanceSpec& current_worker,
    const std::string& node_name,
    const std::string& gpu_device) const {
  if (!naim::HybridDataParallelEnabled(desired_state.inference)) {
    return false;
  }
  for (const auto& instance : desired_state.instances) {
    if (instance.role != naim::InstanceRole::Worker) {
      continue;
    }
    if (instance.name == current_worker.name || instance.node_name != node_name ||
        !instance.gpu_device.has_value() || instance.gpu_device->empty()) {
      continue;
    }
    if (*instance.gpu_device == gpu_device) {
      return true;
    }
  }
  return false;
}

bool DesiredStatePolicyService::UsesLlamaReplicaRuntime(
    const naim::DesiredState& desired_state) const {
  return desired_state.inference.runtime_engine == "llama.cpp";
}

std::string DesiredStatePolicyService::InferInstanceNameForWorker(
    const naim::InstanceSpec& instance) const {
  const auto it = instance.environment.find("NAIM_INFER_INSTANCE_NAME");
  if (it == instance.environment.end()) {
    return {};
  }
  return it->second;
}

void DesiredStatePolicyService::ReservePlacement(
    std::map<std::pair<std::string, std::string>, PlacementUsage>* placement_usage,
    const naim::InstanceSpec& worker) const {
  if (placement_usage == nullptr || !worker.gpu_device.has_value() ||
      worker.gpu_device->empty()) {
    return;
  }
  auto& usage = (*placement_usage)[{worker.node_name, *worker.gpu_device}];
  usage.allocated_fraction += worker.gpu_fraction;
  usage.allocated_memory_mb += worker.memory_cap_mb.value_or(0);
}

const naim::InstanceSpec* DesiredStatePolicyService::FindInferInstance(
    const naim::DesiredState& desired_state) const {
  const auto it = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [](const naim::InstanceSpec& instance) {
        return instance.role == naim::InstanceRole::Infer;
      });
  return it == desired_state.instances.end() ? nullptr : &*it;
}

void DesiredStatePolicyService::RefreshDerivedWorkerMetadata(
    naim::DesiredState* desired_state) const {
  if (desired_state == nullptr) {
    return;
  }

  const bool use_llama_replicas = UsesLlamaReplicaRuntime(*desired_state);
  desired_state->runtime_gpu_nodes.clear();
  desired_state->worker_group.members.clear();

  for (auto& instance : desired_state->instances) {
    if (instance.role != naim::InstanceRole::Worker) {
      continue;
    }

    desired_state->runtime_gpu_nodes.push_back(
        naim::RuntimeGpuNode{
            instance.name,
            instance.node_name,
            instance.gpu_device.value_or(""),
            instance.placement_mode,
            instance.share_mode,
            instance.gpu_fraction,
            instance.priority,
            instance.preemptible,
            instance.memory_cap_mb,
            true,
        });

    naim::WorkerGroupMemberSpec member;
    member.name = instance.name;
    member.infer_instance_name = InferInstanceNameForWorker(instance);
    member.node_name = instance.node_name;
    member.gpu_device = instance.gpu_device.value_or("");
    member.rank = static_cast<int>(desired_state->worker_group.members.size());
    member.gpu_fraction = instance.gpu_fraction;
    member.share_mode = instance.share_mode;
    member.priority = instance.priority;
    member.preemptible = instance.preemptible;
    member.memory_cap_mb = instance.memory_cap_mb;
    member.enabled = true;
    desired_state->worker_group.members.push_back(std::move(member));
  }

  if (desired_state->worker_group.expected_workers <= 0) {
    desired_state->worker_group.expected_workers = naim::DefaultWorkersPerReplica(
        desired_state->inference,
        naim::EligibleWorkerMemberCount(desired_state->worker_group));
  }
  if (desired_state->worker_group.infer_instance_name.empty()) {
    if (const auto* infer = FindInferInstance(*desired_state); infer != nullptr) {
      desired_state->worker_group.infer_instance_name = infer->name;
    }
  }
  if (desired_state->worker_group.rendezvous_host.empty()) {
    desired_state->worker_group.rendezvous_host =
        desired_state->worker_group.infer_instance_name;
  }
  if (use_llama_replicas) {
    std::map<std::string, int> replica_index_by_infer;
    std::map<std::string, int> replica_size_by_infer;
    int next_replica_index = 0;
    for (const auto& member : desired_state->worker_group.members) {
      if (!member.enabled) {
        continue;
      }
      const std::string infer_name =
          member.infer_instance_name.empty() ? desired_state->worker_group.infer_instance_name
                                             : member.infer_instance_name;
      if (replica_index_by_infer.find(infer_name) == replica_index_by_infer.end()) {
        replica_index_by_infer.emplace(infer_name, next_replica_index++);
      }
      ++replica_size_by_infer[infer_name];
    }
    std::map<std::string, int> local_rank_by_infer;
    for (auto& member : desired_state->worker_group.members) {
      if (!member.enabled) {
        continue;
      }
      if (member.infer_instance_name.empty()) {
        member.infer_instance_name = desired_state->worker_group.infer_instance_name;
      }
      const int local_rank = local_rank_by_infer[member.infer_instance_name]++;
      member.rank = local_rank;
      member.replica_group_id = member.infer_instance_name;
      member.replica_index = replica_index_by_infer[member.infer_instance_name];
      member.replica_size = replica_size_by_infer[member.infer_instance_name];
      member.replica_leader = local_rank == 0;
      member.data_parallel_rank = member.replica_index;
      member.data_parallel_size = static_cast<int>(replica_index_by_infer.size());
      member.data_parallel_size_local = 1;
      member.data_parallel_start_rank = member.replica_index;
      member.data_parallel_api_endpoint = false;
      member.data_parallel_head_address =
          desired_state->worker_group.rendezvous_host.empty()
              ? desired_state->worker_group.infer_instance_name
              : desired_state->worker_group.rendezvous_host;
      member.data_parallel_rpc_port =
          desired_state->worker_group.rendezvous_port > 0
              ? desired_state->worker_group.rendezvous_port + 100
              : 29600;
      member.leader = member.replica_leader && member.replica_index == 0;
    }
    return;
  }
  naim::ValidateReplicaPacking(desired_state->inference, desired_state->worker_group);
  naim::AssignReplicaTopology(desired_state->inference, &desired_state->worker_group);
}

void DesiredStatePolicyService::ApplyObservedHostGpuInventory(
    naim::ControllerStore& store,
    naim::DesiredState* desired_state) const {
  if (desired_state == nullptr) {
    return;
  }

  const auto observations = store.LoadHostObservations();
  std::map<std::string, naim::GpuTelemetrySnapshot> telemetry_by_node;
  for (const auto& observation : observations) {
    if (const auto telemetry = runtime_support_.ParseGpuTelemetry(observation);
        telemetry.has_value()) {
      telemetry_by_node[observation.node_name] = *telemetry;
    }
  }

  for (auto& node : desired_state->nodes) {
    const auto telemetry_it = telemetry_by_node.find(node.name);
    if (telemetry_it == telemetry_by_node.end()) {
      continue;
    }
    for (const auto& device : telemetry_it->second.devices) {
      if (device.gpu_device.empty()) {
        continue;
      }
      if (std::find(node.gpu_devices.begin(), node.gpu_devices.end(), device.gpu_device) ==
          node.gpu_devices.end()) {
        node.gpu_devices.push_back(device.gpu_device);
      }
      if (device.total_vram_available && device.total_vram_mb > 0) {
        node.gpu_memory_mb[device.gpu_device] = device.total_vram_mb;
      }
    }
  }
}

std::optional<DesiredStatePolicyService::AutoPlacementDecision>
DesiredStatePolicyService::SelectAutoPlacement(
    const naim::DesiredState& desired_state,
    const std::map<std::pair<std::string, std::string>, PlacementUsage>& placement_usage,
    const PlacementGpuInventory& inventory,
    const naim::InstanceSpec& worker,
    const std::optional<std::string>& requested_node_name,
    const std::optional<std::string>& requested_gpu_device) const {
  std::optional<AutoPlacementDecision> best;
  const std::string selection_policy = EffectiveWorkerSelectionPolicy(desired_state);

  for (std::size_t node_index = 0; node_index < desired_state.nodes.size(); ++node_index) {
    const auto& node = desired_state.nodes[node_index];
    if (!NodeAllowsInstanceRole(node.execution_mode, worker.role)) {
      continue;
    }
    if (requested_node_name.has_value() && node.name != *requested_node_name) {
      continue;
    }
    if (node.gpu_devices.empty()) {
      continue;
    }
    // The worker image is the image of its requested node backend.
    if (naim::EffectiveNodeGpuBackend(desired_state.inference, node.name) !=
        naim::EffectiveNodeGpuBackend(desired_state.inference, worker.node_name)) {
      continue;
    }

    for (std::size_t gpu_index = 0; gpu_index < node.gpu_devices.size(); ++gpu_index) {
      const auto& gpu_device = node.gpu_devices[gpu_index];
      if (requested_gpu_device.has_value() && gpu_device != *requested_gpu_device) {
        continue;
      }
      if (HybridGpuAlreadyAssigned(desired_state, worker, node.name, gpu_device)) {
        continue;
      }

      const auto usage_it = placement_usage.find({node.name, gpu_device});
      const PlacementUsage usage =
          usage_it == placement_usage.end() ? PlacementUsage{} : usage_it->second;
      const double free_fraction = 1.0 - usage.allocated_fraction;
      const double required_fraction = worker.share_mode == GpuShareMode::Exclusive
                                           ? 1.0 : worker.gpu_fraction;
      if (free_fraction + 1e-9 < required_fraction) {
        continue;
      }

      const auto observed_it = inventory.devices.find({node.name, gpu_device});
      if (observed_it == inventory.devices.end()) {
        continue;
      }
      const auto& observed = observed_it->second;
      const int observed_free_vram_mb =
          std::max(0, observed.free_mb - usage.pending_memory_mb);
      const int observed_utilization_pct = observed.utilization_pct.value_or(-1);
      constexpr int kMemoryHeadroomMb = 1024;
      const int requested_mb = worker.memory_cap_mb.value_or(1);
      if (requested_mb > observed.total_mb - usage.allocated_memory_mb ||
          requested_mb > observed_free_vram_mb - kMemoryHeadroomMb) {
        continue;
      }

      AutoPlacementDecision candidate;
      candidate.node_name = node.name;
      candidate.gpu_device = gpu_device;
      candidate.idle_target = usage.allocated_fraction <= 1e-9;
      candidate.upgrade_to_exclusive =
          candidate.idle_target &&
          (worker.share_mode != naim::GpuShareMode::Exclusive ||
           worker.gpu_fraction < 1.0 - 1e-9);
      candidate.allocated_fraction = usage.allocated_fraction;
      candidate.allocated_memory_mb = usage.allocated_memory_mb;
      candidate.observed_free_vram_mb = observed_free_vram_mb;
      candidate.observed_utilization_pct = observed_utilization_pct;
      candidate.node_order = static_cast<int>(node_index);
      candidate.gpu_order = static_cast<int>(gpu_index);
      candidate.score = ScoreAutoPlacementCandidate(
          node,
          gpu_device,
          usage,
          desired_state.inference,
          observed_free_vram_mb,
          observed_utilization_pct,
          requested_node_name,
          requested_gpu_device);

      if (!best.has_value()) {
        best = candidate;
        continue;
      }

      const int candidate_rank = AutoPlacementPolicyRank(selection_policy, candidate);
      const int best_rank = AutoPlacementPolicyRank(selection_policy, *best);
      if (candidate_rank < best_rank ||
          (candidate_rank == best_rank &&
           (candidate.allocated_fraction < best->allocated_fraction - 1e-9 ||
            (std::abs(candidate.allocated_fraction - best->allocated_fraction) <= 1e-9 &&
             (candidate.score > best->score ||
              (candidate.score == best->score &&
               (candidate.node_order < best->node_order ||
                (candidate.node_order == best->node_order &&
                 (candidate.gpu_order < best->gpu_order ||
                  (candidate.gpu_order == best->gpu_order &&
                   (candidate.node_name < best->node_name ||
                    (candidate.node_name == best->node_name &&
                     candidate.gpu_device < best->gpu_device)))))))))))) {
        best = candidate;
      }
    }
  }

  return best;
}

namespace {

std::vector<AppGpuPlacementDevice> AppGpuInventory(
    ControllerStore& store, const DesiredState& state,
    const PlacementGpuInventory& telemetry) {
  std::vector<AppGpuPlacementDevice> inventory;
  inventory.reserve(telemetry.devices.size());
  for (const auto& [key, gpu] : telemetry.devices) {
    inventory.push_back({key.first, key.second, gpu.backend, gpu.total_mb,
                         gpu.free_mb, 0.0, 0, gpu.utilization_pct.value_or(-1)});
  }

  // Free VRAM does not account for reservations that have yet to start.
  for (const auto& plane : store.LoadPlanes()) {
    if (plane.name == state.plane_name || plane.state == "stopped") {
      continue;
    }
    const auto other = store.LoadDesiredState(plane.name);
    if (!other) {
      continue;
    }
    for (const auto& instance : other->instances) {
      if (!instance.gpu_device || instance.role == InstanceRole::Infer) {
        continue;
      }
      for (auto& gpu : inventory) {
        if (gpu.node_name != instance.node_name || gpu.gpu_device != *instance.gpu_device) {
          continue;
        }
        if (instance.share_mode == GpuShareMode::Exclusive ||
            !std::isfinite(instance.gpu_fraction) || instance.gpu_fraction <= 0.0 ||
            instance.gpu_fraction > 1.0) {
          gpu.allocated_fraction = 1.0;
          continue;
        }
        gpu.allocated_fraction += instance.gpu_fraction;
        const int cap = instance.memory_cap_mb.value_or(
            static_cast<int>(std::ceil(gpu.total_memory_mb * instance.gpu_fraction)));
        if (cap <= 0 || cap >= gpu.total_memory_mb - gpu.allocated_memory_mb) {
          gpu.allocated_memory_mb = gpu.total_memory_mb;
        } else {
          gpu.allocated_memory_mb += cap;
        }
      }
    }
  }
  return inventory;
}

std::string GpuPlacementDetails(const PlacementGpuInventory& inventory) {
  std::string details;
  std::size_t count = 0;
  for (const auto& [target, reason] : inventory.rejections) {
    if (++count > 8) {
      return details + ", …";
    }
    details += (details.empty() ? "; " : ", ") + target + "=" + reason;
  }
  return details;
}

void RecordPlacementTelemetry(InstanceSpec& instance, const PlacementGpu& gpu) {
  instance.labels["naim.placement.telemetry_source"] = gpu.source;
  instance.labels["naim.placement.free_vram_mb"] = std::to_string(gpu.free_mb);
  instance.labels["naim.placement.utilization_pct"] =
      gpu.utilization_pct ? std::to_string(*gpu.utilization_pct) : "unknown";
}

void KeepPlacementLabels(InstanceSpec& instance, const InstanceSpec& previous) {
  for (const auto& [key, value] : previous.labels) {
    if (key == "naim.placement" || key.starts_with("naim.placement.")) {
      instance.labels[key] = value;
    }
  }
}

const InstanceSpec* PreviousPlacement(const std::optional<DesiredState>& previous,
                                       const InstanceSpec& instance) {
  if (!previous) {
    return nullptr;
  }
  const auto found = std::find_if(
      previous->instances.begin(), previous->instances.end(), [&](const auto& old) {
        return old.role == instance.role && old.name == instance.name &&
               old.gpu_device && !old.gpu_device->empty() &&
               !old.node_name.empty() && old.private_disk_name == instance.private_disk_name;
      });
  return found == previous->instances.end() ? nullptr : &*found;
}

double ReservedGpuFraction(const InstanceSpec& instance) {
  if (instance.share_mode == GpuShareMode::Exclusive ||
      !std::isfinite(instance.gpu_fraction) || instance.gpu_fraction <= 0.0 ||
      instance.gpu_fraction > 1.0) {
    return 1.0;
  }
  return instance.gpu_fraction;
}

int ReservedGpuMemoryMb(const InstanceSpec& instance, int total_mb) {
  const int cap = instance.memory_cap_mb.value_or(
      static_cast<int>(std::ceil(total_mb * ReservedGpuFraction(instance))));
  return cap > 0 ? std::min(cap, total_mb) : total_mb;
}

bool SameWorkerMemoryRequest(const DesiredState& state, const DesiredState& previous) {
  const auto& current = state.inference;
  const auto& old = previous.inference;
  if (current.runtime_engine != old.runtime_engine || current.llama_ctx_size != old.llama_ctx_size ||
      current.llama_gpu_layers != old.llama_gpu_layers || current.max_model_len != old.max_model_len ||
      current.max_num_seqs != old.max_num_seqs || current.kv_cache_dtype != old.kv_cache_dtype ||
      current.kv_cache_memory_bytes != old.kv_cache_memory_bytes ||
      current.gpu_memory_utilization != old.gpu_memory_utilization ||
      state.bootstrap_model.has_value() != previous.bootstrap_model.has_value()) {
    return false;
  }
  if (!state.bootstrap_model) {
    return true;
  }
  const auto& model = *state.bootstrap_model;
  const auto& old_model = *previous.bootstrap_model;
  return model.model_id == old_model.model_id && model.sha256 == old_model.sha256 &&
         model.source_paths == old_model.source_paths && model.source_url == old_model.source_url &&
         model.source_urls == old_model.source_urls &&
         model.local_path == old_model.local_path && model.quantization == old_model.quantization;
}

}  // namespace

void DesiredStatePolicyService::ResolveDesiredStateDynamicPlacements(
    naim::ControllerStore& store,
    naim::DesiredState* desired_state) const {
  if (desired_state == nullptr) {
    return;
  }

  ApplyObservedHostGpuInventory(store, desired_state);

  const auto telemetry = host_selector_.CollectGpuInventory(store, *desired_state);
  const auto previous = store.LoadDesiredState(desired_state->plane_name);
  const auto plane = store.LoadPlane(desired_state->plane_name);
  const bool already_running = plane && plane->state == "running" && plane->applied_generation > 0;
  const bool same_worker_memory =
      already_running && previous && SameWorkerMemoryRequest(*desired_state, *previous);
  for (auto& instance : desired_state->instances) {
    if (instance.role != InstanceRole::Worker || instance.placement_mode != PlacementMode::Auto ||
        instance.gpu_device || !same_worker_memory) {
      continue;
    }
    const auto* old = PreviousPlacement(previous, instance);
    if (!old || !telemetry.connected_hosts.contains(old->node_name) ||
        (!instance.node_name.empty() && instance.node_name != old->node_name) ||
        instance.memory_cap_mb != old->memory_cap_mb || instance.share_mode != old->share_mode ||
        instance.gpu_fraction != old->gpu_fraction ||
        EffectiveNodeGpuBackend(desired_state->inference, old->node_name) !=
            EffectiveNodeGpuBackend(previous->inference, old->node_name)) {
      continue;
    }
    const auto* node = FindPlaneNodeInventory(*desired_state, old->node_name);
    if (!node || !NodeAllowsInstanceRole(node->execution_mode, instance.role)) {
      continue;
    }
    instance.node_name = old->node_name;
    instance.gpu_device = old->gpu_device;
    instance.environment["NAIM_NODE_NAME"] = instance.node_name;
    instance.environment["NAIM_GPU_DEVICE"] = *instance.gpu_device;
    instance.labels["naim.node"] = instance.node_name;
    KeepPlacementLabels(instance, *old);
  }

  // A re-render must not move an existing private disk. Limit the search
  // to its owner host without turning this decision into a user pin.
  for (auto& app : desired_state->instances) {
    if (!app.app_gpu_placement || app.gpu_device) {
      continue;
    }
    const auto* old = PreviousPlacement(previous, app);
    if (!old ||
        (app.app_gpu_placement->node && app.app_gpu_placement->node != old->node_name)) {
      continue;
    }
    const auto* node = FindPlaneNodeInventory(*desired_state, old->node_name);
    const auto& backend = EffectiveNodeGpuBackend(desired_state->inference, old->node_name);
    const auto& backends = app.app_gpu_placement->backends;
    if (already_running && node && NodeAllowsInstanceRole(node->execution_mode, app.role) &&
        telemetry.connected_hosts.contains(old->node_name) &&
        app.app_gpu_placement->memory_mb == old->memory_cap_mb &&
        app.private_disk_size_gb == old->private_disk_size_gb &&
        backend == EffectiveNodeGpuBackend(previous->inference, old->node_name) &&
        std::find(backends.begin(), backends.end(), backend) != backends.end()) {
      // Live free VRAM excludes this running app's own allocation.
      DesiredStateV2Renderer::ApplyAppGpuPlacement(
          desired_state, &app, old->node_name, *old->gpu_device, old->gpu_fraction);
      KeepPlacementLabels(app, *old);
    } else {
      app.app_gpu_placement->node = old->node_name;
    }
  }

  std::map<PlacementGpuKey, PlacementUsage> placement_usage;
  // Planned quotas use total VRAM. Only capacity absent from the applied
  // placement is also subtracted from the live free VRAM.
  const auto reserve_gpu = [&](const InstanceSpec& instance, const InstanceSpec* applied) {
    if (instance.role == InstanceRole::Infer || !instance.gpu_device ||
        instance.gpu_device->empty()) {
      return;
    }
    const PlacementGpuKey key{instance.node_name, *instance.gpu_device};
    const auto gpu = telemetry.devices.find(key);
    if (gpu == telemetry.devices.end()) {
      return;
    }
    const int total_mb = gpu->second.total_mb;
    const int reserved_mb = ReservedGpuMemoryMb(instance, total_mb);
    const int applied_mb =
        applied && applied->node_name == instance.node_name &&
                applied->gpu_device == instance.gpu_device
            ? ReservedGpuMemoryMb(*applied, total_mb)
            : 0;
    auto& usage = placement_usage[key];
    usage.allocated_fraction = std::min(1.0, usage.allocated_fraction +
                                                 ReservedGpuFraction(instance));
    usage.allocated_memory_mb += std::min(reserved_mb, total_mb - usage.allocated_memory_mb);
    usage.pending_memory_mb += std::min(std::max(0, reserved_mb - applied_mb),
                                       total_mb - usage.pending_memory_mb);
  };
  const auto reserve_plane_gpus = [&](const DesiredState& candidate,
                                      const std::optional<DesiredState>& stored,
                                      const std::optional<PlaneRecord>& record) {
    const bool fully_applied = record && record->state != "stopped" &&
        record->generation > 0 && record->applied_generation >= record->generation;
    std::map<std::string, std::optional<DesiredState>> applied_by_host;
    if (record && !fully_applied && record->state != "stopped") {
      for (const auto& observation : store.LoadHostObservations(std::nullopt, record->name)) {
        if (observation.applied_generation.value_or(0) <= 0 ||
            observation.observed_state_json.empty()) {
          continue;
        }
        try {
          applied_by_host.emplace(observation.node_name,
                                  DeserializeDesiredStateJson(observation.observed_state_json));
        } catch (const std::exception&) {
          // A missing snapshot leaves the promise pending.
        }
      }
    }
    for (const auto& instance : candidate.instances) {
      if (!instance.gpu_device || instance.role == InstanceRole::Infer) {
        continue;
      }
      const auto host = applied_by_host.find(instance.node_name);
      const auto* applied = fully_applied ? PreviousPlacement(stored, instance)
          : host != applied_by_host.end() ? PreviousPlacement(host->second, instance) : nullptr;
      reserve_gpu(instance, applied);
    }
  };
  reserve_plane_gpus(*desired_state, previous, plane);
  for (const auto& other_plane : store.LoadPlanes()) {
    if (other_plane.name == desired_state->plane_name || other_plane.state == "stopped") {
      continue;
    }
    const auto other = store.LoadDesiredState(other_plane.name);
    if (other) {
      reserve_plane_gpus(*other, other, other_plane);
    }
  }

  for (auto& instance : desired_state->instances) {
    if (instance.role != naim::InstanceRole::Worker) {
      continue;
    }

    const bool has_gpu_device =
        instance.gpu_device.has_value() && !instance.gpu_device->empty();
    if (instance.placement_mode == naim::PlacementMode::Manual && !has_gpu_device) {
      throw naim::PlaneRequestRefused(
          "worker '" + instance.name +
          "' uses placement_mode=manual but does not specify gpu_device");
    }
    if (has_gpu_device) {
      continue;
    }

    // A user pin is final. Without one, the task 07 in-process hand-off:
    // the local node selector picks the host, and SelectAutoPlacement then
    // performs the GPU-level selection on that host (hand-off rule).
    const std::optional<std::string> user_requested_node_name =
        instance.node_name.empty() ? std::nullopt
                                   : std::optional<std::string>(instance.node_name);
    std::optional<std::string> requested_node_name = user_requested_node_name;
    if (!user_requested_node_name.has_value()) {
      requested_node_name =
          host_selector_.SelectHost(telemetry, *desired_state, instance);
    }
    auto placement = SelectAutoPlacement(
        *desired_state,
        placement_usage,
        telemetry,
        instance,
        requested_node_name,
        std::nullopt);
    // Safety net: the selector only sees aggregate host load. If the host it
    // pinned cannot actually fit this worker (capacity, memory cap, ...),
    // retry unpinned so the legacy combined decision applies. A user pin is
    // never retried — it must fail loud.
    if (!placement.has_value() && !user_requested_node_name.has_value() &&
        requested_node_name.has_value()) {
      requested_node_name = std::nullopt;
      placement = SelectAutoPlacement(
          *desired_state,
          placement_usage,
          telemetry,
          instance,
          requested_node_name,
          std::nullopt);
    }
    if (!placement.has_value()) {
      if (requested_node_name.has_value()) {
        throw naim::PlaneRequestRefused(
            "worker '" + instance.name +
            "' could not be assigned to any GPU on node '" +
            *requested_node_name +
            "'; wait for fresh host GPU telemetry or free capacity" +
            GpuPlacementDetails(telemetry));
      }
      throw naim::PlaneRequestRefused(
          "worker '" + instance.name +
          "' could not be assigned to any GPU; wait for fresh host GPU telemetry or free capacity" +
          GpuPlacementDetails(telemetry));
    }

    instance.node_name = placement->node_name;
    instance.gpu_device = placement->gpu_device;
    if (placement->upgrade_to_exclusive) {
      instance.share_mode = naim::GpuShareMode::Exclusive;
      instance.gpu_fraction = 1.0;
    }
    instance.environment["NAIM_NODE_NAME"] = instance.node_name;
    instance.environment["NAIM_GPU_DEVICE"] = *instance.gpu_device;
    instance.labels["naim.node"] = instance.node_name;
    instance.labels["naim.placement"] = "auto";
    instance.labels["naim.placement.mode"] = naim::ToString(instance.placement_mode);
    instance.labels["naim.placement.action"] =
        placement->upgrade_to_exclusive ? "upgrade-to-exclusive" : "auto-assign";
    instance.labels["naim.placement.score"] = std::to_string(placement->score);
    if (!user_requested_node_name.has_value()) {
      instance.labels.erase("naim.requested.node");
    } else {
      instance.labels["naim.requested.node"] = *user_requested_node_name;
    }
    instance.labels.erase("naim.requested.gpu");

    ReservePlacement(&placement_usage, instance);
    const PlacementGpuKey key{placement->node_name, placement->gpu_device};
    auto& usage = placement_usage.at(key);
    const auto& gpu = telemetry.devices.at(key);
    usage.pending_memory_mb += instance.memory_cap_mb.value_or(placement->observed_free_vram_mb);
    RecordPlacementTelemetry(instance, gpu);
  }

  if (std::any_of(desired_state->instances.begin(), desired_state->instances.end(),
                  [](const auto& instance) {
                    return instance.app_gpu_placement && !instance.gpu_device;
                  })) {
    auto candidate = *desired_state;
    try {
      DesiredStateV2Renderer::ResolveAppGpuPlacements(
          &candidate, AppGpuInventory(store, candidate, telemetry));
    } catch (const PlaneRequestRefused& error) {
      throw PlaneRequestRefused(std::string(error.what()) + GpuPlacementDetails(telemetry));
    }
    for (std::size_t i = 0; i < candidate.instances.size(); ++i) {
      auto& app = candidate.instances[i];
      if (app.app_gpu_placement && app.gpu_device && !desired_state->instances[i].gpu_device) {
        const auto* old = PreviousPlacement(previous, app);
        const auto gpu = telemetry.devices.find({app.node_name, *app.gpu_device});
        if ((!old || old->node_name != app.node_name || old->gpu_device != app.gpu_device) &&
            gpu != telemetry.devices.end()) {
          RecordPlacementTelemetry(app, gpu->second);
        }
      }
      app.app_gpu_placement = desired_state->instances[i].app_gpu_placement;
    }
    *desired_state = std::move(candidate);
  }
  RefreshDerivedWorkerMetadata(desired_state);
}

}  // namespace naim::controller
