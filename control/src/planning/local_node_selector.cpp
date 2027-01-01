#include "naim/control/planning/local_node_selector.h"

#include <algorithm>
#include <chrono>
#include <map>

#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/planning/node_load.h"

namespace naim::controller {
namespace {

constexpr auto kSharedMemoryMaxAgeSeconds = 15;
constexpr int kSharedMemoryMinimumReserveMb = 16 * 1024;
constexpr int kSharedMemoryReserveDivisor = 8;

}  // namespace

naim::NodeSelectionAvailability MapNodeAvailability(
    naim::NodeAvailability availability) {
  switch (availability) {
    case naim::NodeAvailability::Active:
      return naim::NodeSelectionAvailability::kAvailable;
    case naim::NodeAvailability::Draining:
      return naim::NodeSelectionAvailability::kDraining;
    case naim::NodeAvailability::Unavailable:
      return naim::NodeSelectionAvailability::kUnavailable;
  }
  return naim::NodeSelectionAvailability::kUnavailable;
}

LocalNodeSelector::LocalNodeSelector(std::int64_t max_age_ms,
                                     const TelemetryLiveStore* telemetry)
    : telemetry_(telemetry) {
  freshness_policy_.max_age_ms = max_age_ms;
}

std::vector<naim::NodeState> LocalNodeSelector::BuildNodeStates(
    const std::vector<LocalNodeInput>& inputs, std::int64_t now_ms) const {
  std::vector<naim::NodeState> states;
  states.reserve(inputs.size());
  for (const auto& input : inputs) {
    naim::NodeState state;
    state.load = naim::ToNodeLoadSnapshot(input.workload, input.node_name,
                                          input.observed_at_ms);
    // Missing or expired telemetry is stale: a node with no trustworthy
    // load data is never treated as "free".
    const auto freshness = naim::ClassifySnapshot(input.observed_at_ms,
                                                  now_ms, freshness_policy_);
    state.load.stale = freshness != naim::NodeSnapshotState::kFresh;
    state.availability = MapNodeAvailability(input.availability);
    states.push_back(std::move(state));
  }
  return states;
}

naim::NodeSelectionResult LocalNodeSelector::Select(
    const naim::NodeSelectionRequest& request,
    const std::vector<naim::NodeState>& states) const {
  // The local policy is exactly the reference least-loaded policy; the
  // value of the local implementation is in BuildNodeStates (producer) and
  // in consuming the controller's own data, not in a second ranking rule.
  const naim::LeastLoadedNodeSelector policy;
  return policy.Select(request, states);
}

std::optional<std::string> LocalNodeSelector::SelectHost(
    naim::ControllerStore& store,
    const naim::DesiredState& desired_state,
    const naim::InstanceSpec& worker) const {
  return SelectHost(CollectGpuInventory(store, desired_state), desired_state, worker);
}

std::optional<std::string> LocalNodeSelector::SelectHost(
    const PlacementGpuInventory& inventory,
    const naim::DesiredState& desired_state,
    const naim::InstanceSpec& worker) const {
  const auto inputs = BuildLocalInputs(inventory, desired_state, worker);
  const auto node_states = BuildNodeStates(inputs, inventory.collected_at_ms);
  const auto selection = Select(naim::NodeSelectionRequest{}, node_states);
  return selection.outcome == naim::NodeSelectionOutcome::kSelected
             ? selection.selected_node : std::nullopt;
}

PlacementGpuInventory LocalNodeSelector::CollectGpuInventory(
    naim::ControllerStore& store, const naim::DesiredState& desired_state) const {
  PlacementGpuInventory inventory;
  inventory.collected_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  const auto observations = store.LoadHostObservations();
  const auto overrides = runtime_support_.BuildAvailabilityOverrideMap(
      store.LoadNodeAvailabilityOverrides());
  const auto fresh_age = [&](const std::string& timestamp) -> std::optional<long long> {
    const auto age = runtime_support_.HeartbeatAgeSeconds(timestamp);
    if (!age || *age < -5 || *age * 1000LL > freshness_policy_.max_age_ms) {
      return std::nullopt;
    }
    return std::max(0LL, *age);
  };

  for (const auto& node : desired_state.nodes) {
    const auto& name = node.name;
    const auto host = store.LoadRegisteredHost(name);
    if (!host || host->registration_state != "registered" ||
        host->session_state != "connected") {
      inventory.rejections[name] = "host_not_connected";
      continue;
    }
    if (!fresh_age(host->last_heartbeat_at)) {
      inventory.rejections[name] = "host_heartbeat_stale";
      continue;
    }
    const auto availability = runtime_support_.ResolveNodeAvailability(overrides, name);
    if (availability != NodeAvailability::Unavailable) {
      inventory.connected_hosts.insert(name);
    }
    if (availability != NodeAvailability::Active) {
      inventory.rejections[name] = availability == NodeAvailability::Draining
                                       ? "host_draining" : "host_unavailable";
      continue;
    }

    std::optional<naim::GpuTelemetrySnapshot> newest;
    std::optional<long long> newest_age;
    bool newest_failed = false;
    bool newest_matches_plane = false;
    for (const auto& observation : observations) {
      if (observation.node_name != name || !fresh_age(observation.heartbeat_at)) {
        continue;
      }
      auto snapshot = runtime_support_.ParseGpuTelemetry(observation);
      if (!snapshot || snapshot->source == "not-applicable") {
        continue;
      }
      const auto age = fresh_age(snapshot->collected_at);
      const bool matches_plane = observation.plane_name == desired_state.plane_name;
      if (!age || (newest_age && (*age > *newest_age ||
              (*age == *newest_age && (newest_matches_plane || !matches_plane))))) {
        continue;
      }
      newest_failed = observation.status == HostObservationStatus::Failed;
      newest_matches_plane = matches_plane;
      newest_age = age;
      newest = std::move(snapshot);
    }
    if (telemetry_ && !newest_failed) {
      auto live = telemetry_->LatestGpuObservation(name);
      const auto shared_pool = [](const GpuTelemetrySnapshot& snapshot) {
        return std::ranges::any_of(snapshot.devices, [](const auto& device) {
          return device.shared_system_memory.has_value();
        });
      };
      if (live && (shared_pool(*live) || (newest && shared_pool(*newest)))) {
        const auto age = fresh_age(live->collected_at);
        if (age && (!newest_age || *age <= *newest_age)) {
          newest = std::move(live);
          newest_age = age;
        }
      }
    }
    if (!newest) {
      inventory.rejections[name] = "gpu_telemetry_missing_or_stale";
      continue;
    }
    if (newest->degraded || newest_failed) {
      if (newest_failed) {
        inventory.connected_hosts.erase(name);
      }
      inventory.rejections[name] = "gpu_telemetry_degraded";
      continue;
    }
    const auto backend = newest->ReportedBackend();
    if (backend != naim::EffectiveNodeGpuBackend(desired_state.inference, name)) {
      inventory.rejections[name] = "gpu_backend_mismatch";
      continue;
    }
    if (newest->devices.empty()) {
      inventory.rejections[name] = "gpu_devices_missing";
    }
    for (const auto& device : newest->devices) {
      if (device.gpu_device.empty()) {
        continue;
      }
      auto free_mb = device.FreeMemoryBudgetMb();
      int total_mb = device.total_vram_mb;
      auto source = newest->source;
      const PlacementGpuKey key{name, device.gpu_device};
      if (!free_mb && backend == "cuda" && newest->devices.size() == 1 &&
          (source == "nvml" || source == "nvidia-smi") &&
          device.shared_system_memory && !device.total_vram_available &&
          !device.used_vram_available && !device.free_vram_available) {
        if (*newest_age > kSharedMemoryMaxAgeSeconds) {
          inventory.rejections[name + "/" + device.gpu_device] = "shared_memory_budget_stale";
          continue;
        }
        // Keep a reserve for the OS and other CPU-side allocations. The
        // existing device ledger deducts unapplied GPU reservations once.
        const auto& memory = *device.shared_system_memory;
        const int reserve_mb = std::max(kSharedMemoryMinimumReserveMb,
                                       memory.total_mb / kSharedMemoryReserveDivisor);
        total_mb = std::max(0, memory.total_mb - reserve_mb);
        free_mb = std::max(0, memory.available_mb - reserve_mb);
        source = "linux-meminfo";
      }
      if (!free_mb) {
        inventory.rejections[name + "/" + device.gpu_device] = "gpu_memory_budget_unknown";
        continue;
      }
      if (*free_mb == 0) {
        inventory.rejections[name + "/" + device.gpu_device] = "gpu_memory_budget_exhausted";
        continue;
      }
      inventory.devices.emplace(key, PlacementGpu{
          backend, std::move(source), total_mb, *free_mb,
          device.UtilizationPercent(),
          inventory.collected_at_ms - *newest_age * 1000LL});
    }
  }
  return inventory;
}

std::vector<LocalNodeInput> LocalNodeSelector::BuildLocalInputs(
    const PlacementGpuInventory& inventory,
    const naim::DesiredState& desired_state,
    const naim::InstanceSpec& worker) const {
  // The allocation ledger is the same view the placement flow reserves:
  // every worker that already carries a gpu_device contributes its fraction.
  // Desired-state instances are updated in place as workers get placed
  // (including upgrades to exclusive), so this mirrors the caller's ledger.
  std::map<std::pair<std::string, std::string>, double> allocated_fraction;
  for (const auto& instance : desired_state.instances) {
    if (instance.role != naim::InstanceRole::Worker ||
        !instance.gpu_device.has_value() || instance.gpu_device->empty()) {
      continue;
    }
    allocated_fraction[{instance.node_name, *instance.gpu_device}] +=
        instance.gpu_fraction;
  }

  std::vector<LocalNodeInput> inputs;
  for (const auto& node : desired_state.nodes) {
    if (!naim::NodeAllowsInstanceRole(node.execution_mode, worker.role)) {
      continue;
    }
    double host_load = 1.0;
    std::int64_t observed_at_ms = 0;
    for (const auto& [key, gpu] : inventory.devices) {
      if (key.first != node.name) {
        continue;
      }
      const auto usage = allocated_fraction.find(key);
      const double reserved = usage == allocated_fraction.end()
                                  ? 0.0 : std::clamp(usage->second, 0.0, 1.0);
      const double observed = 1.0 - static_cast<double>(gpu.free_mb) / gpu.total_mb;
      host_load = std::min(host_load, std::max(reserved, observed));
      observed_at_ms = std::max(observed_at_ms, gpu.observed_at_ms);
    }
    if (observed_at_ms == 0) {
      continue;
    }

    LocalNodeInput input;
    input.node_name = node.name;
    input.workload.gpu = static_cast<float>(host_load);
    input.workload.max = static_cast<float>(host_load);
    input.observed_at_ms = observed_at_ms;
    inputs.push_back(std::move(input));
  }
  return inputs;
}

}  // namespace naim::controller
