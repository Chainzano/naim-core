#include "naim/control/planning/local_node_selector.h"

#include <algorithm>
#include <chrono>
#include <map>

#include "naim/planning/node_load.h"

namespace naim::controller {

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

LocalNodeSelector::LocalNodeSelector(std::int64_t max_age_ms) {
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
  const std::int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  const auto inputs = BuildLocalInputs(store, desired_state, worker, now_ms);
  if (inputs.empty()) {
    return std::nullopt;
  }
  const auto node_states = BuildNodeStates(inputs, now_ms);
  const auto selection = Select(naim::NodeSelectionRequest{}, node_states);
  if (selection.outcome != naim::NodeSelectionOutcome::kSelected ||
      !selection.selected_node.has_value()) {
    return std::nullopt;
  }
  return selection.selected_node;
}

std::vector<LocalNodeInput> LocalNodeSelector::BuildLocalInputs(
    naim::ControllerStore& store,
    const naim::DesiredState& desired_state,
    const naim::InstanceSpec& worker,
    std::int64_t now_ms) const {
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

  // Observed GPU VRAM headroom, plus the heartbeat of the freshest
  // parseable telemetry per host (hosts without parseable telemetry stay
  // stale — missing data is never treated as "free").
  std::map<std::pair<std::string, std::string>, int> observed_free_vram_mb;
  std::map<std::string, std::string> host_heartbeat_at;
  for (const auto& observation : store.LoadHostObservations()) {
    if (const auto telemetry = runtime_support_.ParseGpuTelemetry(observation);
        telemetry.has_value()) {
      host_heartbeat_at[observation.node_name] = observation.heartbeat_at;
      for (const auto& device : telemetry->devices) {
        if (!device.gpu_device.empty()) {
          observed_free_vram_mb[{observation.node_name, device.gpu_device}] =
              device.free_vram_mb;
        }
      }
    }
  }

  const auto availability_overrides = runtime_support_.BuildAvailabilityOverrideMap(
      store.LoadNodeAvailabilityOverrides());

  std::vector<LocalNodeInput> inputs;
  for (const auto& node : desired_state.nodes) {
    // Capability filtering is the producer's job: the host must accept the
    // worker's role and expose at least one GPU device to place on.
    if (!naim::NodeAllowsInstanceRole(node.execution_mode, worker.role) ||
        node.gpu_devices.empty()) {
      continue;
    }

    // Host load = the pressure of the host's most free GPU. This mirrors
    // the legacy combined scorer's implicit host preference: a host with a
    // free GPU ranks first, and among loaded hosts the least-allocated GPU
    // wins. Pressure combines the allocation ledger with the freshest
    // observed VRAM headroom.
    double host_load = 1.0;
    for (const auto& gpu_device : node.gpu_devices) {
      const auto usage_it = allocated_fraction.find({node.name, gpu_device});
      const double usage_fraction =
          usage_it == allocated_fraction.end()
              ? 0.0
              : std::clamp(usage_it->second, 0.0, 1.0);
      double gpu_pressure = usage_fraction;
      const auto headroom_it = observed_free_vram_mb.find({node.name, gpu_device});
      const auto memory_it = node.gpu_memory_mb.find(gpu_device);
      if (headroom_it != observed_free_vram_mb.end() &&
          memory_it != node.gpu_memory_mb.end() && memory_it->second > 0) {
        const double free_fraction =
            std::clamp(static_cast<double>(headroom_it->second) /
                           static_cast<double>(memory_it->second),
                       0.0, 1.0);
        gpu_pressure = std::max(gpu_pressure, 1.0 - free_fraction);
      }
      host_load = std::min(host_load, gpu_pressure);
    }

    // Freshness: Unix millis of the freshest parseable GPU telemetry. 0
    // means not freshness-classifiable — such a host is treated as stale,
    // never as free.
    std::int64_t observed_at_ms = 0;
    const auto heartbeat_it = host_heartbeat_at.find(node.name);
    if (heartbeat_it != host_heartbeat_at.end() && !heartbeat_it->second.empty()) {
      if (const auto age_seconds =
              runtime_support_.TimestampAgeSeconds(heartbeat_it->second);
          age_seconds.has_value()) {
        observed_at_ms = now_ms - *age_seconds * 1000;
      }
    }

    LocalNodeInput input;
    input.node_name = node.name;
    input.workload.cpu = 0.0f;  // no host-level CPU signal in this flow
    input.workload.gpu = static_cast<float>(host_load);
    input.workload.disk = 0.0f;
    input.workload.min = 0.0f;
    input.workload.max = static_cast<float>(host_load);
    input.observed_at_ms = observed_at_ms;
    input.availability =
        runtime_support_.ResolveNodeAvailability(availability_overrides, node.name);
    inputs.push_back(std::move(input));
  }
  return inputs;
}

}  // namespace naim::controller
