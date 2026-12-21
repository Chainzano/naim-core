#pragma once

#include <vector>

#include "naim/runtime/runtime_status.h"

namespace naim::controller {

// Shared node-workload aggregation: the single implementation of the
// "telemetry frames -> {cpu,gpu,disk} utilization" semantics every
// consumer that must agree on the numbers goes through (the live store's
// total/per-node workload, the network-snapshot source's controller
// aggregate).
//
// Semantics (all values are 0..1):
//   cpu   = mean memory pressure (1 - available/total) over nodes that
//           report memory totals
//   gpu   = mean VRAM utilization (used/total) over GPU devices that
//           report VRAM totals
//   disk  = mean disk utilization (used/total) over disks that report
//           byte totals
//   min/max = min/max over {cpu, gpu, disk}
// Dimensions whose denominator is zero are skipped, so the result is
// never NaN/inf. A zero value means "no data", not "no load"; consumers
// that must distinguish the two should consult the freshness policy.
struct NodeWorkloadAccumulator {
  float cpu_sum = 0;
  int cpu_count = 0;
  float gpu_sum = 0;
  int gpu_count = 0;
  float disk_sum = 0;
  int disk_count = 0;
};

// Accumulates one telemetry frame's dimension utilization. A dimension
// whose denominator is zero (no usable telemetry) is skipped entirely, so
// missing data never counts as zero load in the average.
void AccumulateNodeWorkload(const naim::HostTelemetryFrame& frame,
                            NodeWorkloadAccumulator* acc);

// Finalizes the accumulator into an aggregate frame; skipped dimensions
// stay 0 ("no data").
naim::HostTotalTelemetryFrame BuildWorkloadFrame(
    const NodeWorkloadAccumulator& acc);

// Aggregate workload over a set of node frames (e.g. every host of one
// fleet). Empty input yields an all-zero frame ("no data").
naim::HostTotalTelemetryFrame AggregateFleetWorkload(
    const std::vector<naim::HostTelemetryFrame>& frames);

}  // namespace naim::controller