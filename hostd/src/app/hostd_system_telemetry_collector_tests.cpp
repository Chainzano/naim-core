#include "naim/host/app/hostd_system_telemetry_collector.h"
#include "naim/runtime/gpu_telemetry_policy.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int hostd_system_telemetry_collector_tests() {
  using naim::hostd::HostdSystemTelemetryCollector;
  naim::DesiredState state;
  naim::NodeInventory storage;
  storage.name = "storage";
  state.nodes.push_back(storage);
  Expect(!naim::GpuTelemetryExpected(state, "storage"),
         "CPU-only storage does not need GPU telemetry");
  Expect(naim::GpuTelemetryExpected(state, "unknown"),
         "missing inventory must not hide a GPU fault");
  state.nodes.front().gpu_devices = {"0"};
  Expect(naim::GpuTelemetryExpected(state, "storage"),
         "GPU inventory requires telemetry");
  state.nodes.front().gpu_devices.clear();
  naim::InstanceSpec worker;
  worker.node_name = "storage";
  worker.gpu_device = "0";
  state.instances.push_back(worker);
  Expect(naim::GpuTelemetryExpected(state, "storage"),
         "GPU assignment requires telemetry even if inventory is empty");

  const auto unified_memory =
      HostdSystemTelemetryCollector::ParseNvidiaSmiQueryOutput(
          "0, [N/A], [N/A], [N/A], 12, 48\n");
  Expect(unified_memory.has_value(),
         "nvidia-smi fallback must retain unified-memory GPUs");
  Expect(unified_memory->devices.size() == 1,
         "unified-memory nvidia-smi output must report one GPU");
  Expect(!unified_memory->degraded,
         "successful nvidia-smi telemetry must not degrade unified-memory GPUs");
  const auto& unified_device = unified_memory->devices.front();
  Expect(unified_device.gpu_device == "0", "GPU index mismatch");
  Expect(unified_device.total_vram_mb == 0 &&
             unified_device.used_vram_mb == 0 &&
             unified_device.free_vram_mb == 0,
         "N/A dedicated-memory metrics must remain zero");
  Expect(unified_device.gpu_utilization_pct == 12, "GPU utilization mismatch");
  Expect(unified_device.temperature_available &&
             unified_device.temperature_c == 48,
         "GPU temperature mismatch");

  const auto discrete_memory =
      HostdSystemTelemetryCollector::ParseNvidiaSmiQueryOutput(
          "1, 24576, 4096, 20480, 33, N/A\n");
  Expect(discrete_memory.has_value() && discrete_memory->devices.size() == 1,
         "ordinary nvidia-smi output must remain supported");
  Expect(!discrete_memory->degraded,
         "successful nvidia-smi telemetry must not degrade discrete GPUs");
  Expect(discrete_memory->devices.front().total_vram_mb == 24576,
         "dedicated GPU memory mismatch");
  Expect(!discrete_memory->devices.front().temperature_available,
         "N/A temperature must remain unavailable");

  const auto unavailable_metrics =
      HostdSystemTelemetryCollector::ParseNvidiaSmiQueryOutput(
          "0, N/A, N/A, N/A, N/A, N/A\n");
  Expect(unavailable_metrics.has_value() && unavailable_metrics->degraded,
         "nvidia-smi output without usable metrics must remain degraded");

  Expect(!HostdSystemTelemetryCollector::ParseNvidiaSmiQueryOutput(
              "nvidia-smi: command not found\n")
              .has_value(),
         "invalid nvidia-smi output must allow later telemetry fallbacks");

  std::cout << "ok: hostd-system-telemetry-nvidia-smi-fallback\n";
  return 0;
}
