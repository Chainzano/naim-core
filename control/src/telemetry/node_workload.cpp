#include "naim/control/telemetry/node_workload.h"

#include <algorithm>

namespace naim::controller {

void AccumulateNodeWorkload(const naim::HostTelemetryFrame& frame,
                            NodeWorkloadAccumulator* acc) {
  if (frame.cpu.total_memory_bytes > 0) {
    acc->cpu_sum +=
        1 - frame.cpu.available_memory_bytes /
                static_cast<float>(frame.cpu.total_memory_bytes);
    acc->cpu_count++;
  }

  for (const auto& gpu: frame.gpu.devices) {
    if (gpu.total_vram_mb == 0)
      continue;
    acc->gpu_sum += gpu.used_vram_mb / static_cast<float>(gpu.total_vram_mb);
    acc->gpu_count++;
  }

  for (const auto& disk: frame.disk.items) {
    if (disk.total_bytes == 0)
      continue;
    acc->disk_sum +=
        disk.used_bytes / static_cast<float>(disk.total_bytes);
    acc->disk_count++;
  }
}

naim::HostTotalTelemetryFrame BuildWorkloadFrame(
    const NodeWorkloadAccumulator& acc) {
  naim::HostTotalTelemetryFrame total;
  if (acc.cpu_count > 0)
    total.cpu = acc.cpu_sum / acc.cpu_count;
  if (acc.gpu_count > 0)
    total.gpu = acc.gpu_sum / acc.gpu_count;
  if (acc.disk_count > 0)
    total.disk = acc.disk_sum / acc.disk_count;

  total.max = std::max({total.cpu, total.gpu, total.disk});
  total.min = std::min({total.cpu, total.gpu, total.disk});
  return total;
}

naim::HostTotalTelemetryFrame AggregateFleetWorkload(
    const std::vector<naim::HostTelemetryFrame>& frames) {
  NodeWorkloadAccumulator acc;
  for (const auto& frame: frames) {
    AccumulateNodeWorkload(frame, &acc);
  }
  return BuildWorkloadFrame(acc);
}

}  // namespace naim::controller