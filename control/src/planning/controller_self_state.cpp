#include "naim/control/planning/controller_self_state.h"

#include <algorithm>
#include <utility>

#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/planning/node_freshness.h"
#include "naim/planning/node_load.h"
#include "naim/planning/node_selection_config.h"
#include "naim/runtime/runtime_status.h"
#include "naim/control/telemetry/node_workload.h"

namespace naim::controller {

naim::NodeState BuildLocalControllerSelfState(
    naim::ControllerStore& store, const std::string& controller_name,
    std::int64_t now_ms, std::int64_t max_age_ms, double overload_threshold) {
  // One telemetry frame per host observation; missing or unparseable
  // dimensions are skipped by the accumulator (they never count as zero
  // load).
  std::vector<naim::HostTelemetryFrame> frames;
  std::int64_t observed_at_ms = 0;
  // Total GPU devices across the fleet (0 = a pure CPU node): the leader
  // election prefers CPU-only controllers.
  int machine_count = 0;
  int idle_machine_count = 0;
  int gpu_device_count = 0;
  // Total fleet memory in bytes, summed over the parsed CPU telemetry.
  std::int64_t fleet_memory_bytes = 0;
  ControllerRuntimeSupportService runtime_support;
  for (const auto& observation : store.LoadHostObservations()) {
    if (observation.node_name.empty()) {
      continue;
    }
    naim::HostTelemetryFrame frame;
    frame.node_name = observation.node_name;
    bool has_telemetry = false;
    if (const auto cpu = runtime_support.ParseCpuTelemetry(observation);
        cpu.has_value()) {
      frame.cpu = *cpu;
      fleet_memory_bytes += static_cast<std::int64_t>(cpu->total_memory_bytes);
      has_telemetry = true;
    }
    if (const auto gpu = runtime_support.ParseGpuTelemetry(observation);
        gpu.has_value()) {
      frame.gpu = *gpu;
      gpu_device_count += static_cast<int>(gpu->devices.size());
      has_telemetry = true;
    }
    if (const auto disk = runtime_support.ParseDiskTelemetry(observation);
        disk.has_value()) {
      frame.disk = *disk;
      has_telemetry = true;
    }
    if (!has_telemetry) {
      continue;
    }
    ++machine_count;
    // Machine-granular headroom: a host counts as idle when its own dominant
    // load stays below the shared overload threshold.
    const auto host_load = naim::ToNodeLoadSnapshot(
        AggregateFleetWorkload({frame}), observation.node_name,
        observed_at_ms);
    if (!naim::IsNodeOverloaded(host_load, overload_threshold))
      ++idle_machine_count;
    frames.push_back(std::move(frame));

    // The aggregate is built from the latest frame of every host, so its
    // freshness is that of the freshest parseable heartbeat.
    if (const auto age_seconds =
            runtime_support.HeartbeatAgeSeconds(observation.heartbeat_at);
        age_seconds.has_value()) {
      observed_at_ms = std::max(
          observed_at_ms,
          now_ms - static_cast<std::int64_t>(*age_seconds) * 1000);
    }
  }

  const auto aggregate = AggregateFleetWorkload(frames);
  naim::NodeState state;
  state.load = naim::ToNodeLoadSnapshot(aggregate, controller_name,
                                        observed_at_ms);
  naim::NodeFreshnessPolicy freshness;
  freshness.max_age_ms = max_age_ms;
  state.load.stale =
      naim::ClassifySnapshot(observed_at_ms, now_ms, freshness) !=
      naim::NodeSnapshotState::kFresh;
  state.availability =
      naim::IsNodeOverloaded(state.load, overload_threshold)
          ? naim::NodeSelectionAvailability::kOverloaded
          : naim::NodeSelectionAvailability::kAvailable;
  state.controller_name = controller_name;
  state.gpu_count = gpu_device_count;
  state.machine_count = machine_count;
  state.idle_machine_count = idle_machine_count;
  // Total fleet memory from the parsed CPU telemetry (0 = none reported).
  state.memory_bytes = fleet_memory_bytes;
  // platform/model stay empty (not reported): the controller has no
  // fleet-wide platform/model source yet; the delegation target selection
  // treats an unreported capability as ineligible for a matching task.
  return state;
}

}  // namespace naim::controller
