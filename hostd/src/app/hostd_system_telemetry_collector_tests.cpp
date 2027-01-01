#include "naim/host/app/hostd_system_telemetry_collector.h"
#include "naim/runtime/gpu_telemetry_policy.h"

#include <iostream>
#include <sstream>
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
  Expect(!unified_device.FreeMemoryBudgetMb() && !unified_device.total_vram_available &&
             !unified_device.used_vram_available && !unified_device.free_vram_available &&
             unified_device.UtilizationPercent() == 12,
         "unknown memory must not hide a known utilization value");
  Expect(unified_device.temperature_available &&
             unified_device.temperature_c == 48,
         "GPU temperature mismatch");

  constexpr auto gb10_query = "0, NVIDIA GB10, [N/A]\n";
  auto observed_shared = *unified_memory;
  std::istringstream host_memory(
      "MemTotal: 125829120 kB\nHugePages_Total: 0\nMemAvailable: 0 kB\n");
  HostdSystemTelemetryCollector::ApplyNvidiaSharedMemoryObservation(
      observed_shared, gb10_query, host_memory);
  const auto parsed_shared = naim::DeserializeGpuTelemetryJson(
      naim::SerializeGpuTelemetryJson(observed_shared));
  const auto& shared = parsed_shared.devices.front().shared_system_memory;
  Expect(shared && shared->total_mb == 122880 && shared->available_mb == 0 &&
             !parsed_shared.devices.front().FreeMemoryBudgetMb(),
         "measured zero GB10 headroom must survive without creating dedicated VRAM");

  for (const auto* invalid : {
       "MemTotal: 10000 kB\n", "MemTotal: 10000 kB\nMemAvailable: 10001 kB\n",
       "MemTotal: 10000 kB\nMemAvailable: 5 MB\n",
       "MemTotal: 10000 kB\nMemAvailable: 5 kB\nMemAvailable: 4 kB\n"}) {
    auto snapshot = *unified_memory;
    std::istringstream memory(invalid);
    HostdSystemTelemetryCollector::ApplyNvidiaSharedMemoryObservation(
        snapshot, gb10_query, memory);
    Expect(!snapshot.devices.front().shared_system_memory,
           "invalid MemAvailable evidence created a GB10 budget");
  }
  for (const auto* invalid : {
       "0, NVIDIA RTX, N/A", "0, NVIDIA GB10, 0", "1, NVIDIA GB10, N/A",
       "0, NVIDIA GB10, N/A\n1, NVIDIA GB10, N/A"}) {
    auto snapshot = *unified_memory;
    std::istringstream memory("MemTotal: 10000 kB\nMemAvailable: 5000 kB\n");
    HostdSystemTelemetryCollector::ApplyNvidiaSharedMemoryObservation(
        snapshot, invalid, memory);
    Expect(!snapshot.devices.front().shared_system_memory,
           "unconfirmed GPU identity created a shared memory budget");
  }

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
  Expect(discrete_memory->devices.front().FreeMemoryBudgetMb() == 20480,
         "the planner must get the measured memory budget");
  const auto full_idle_gpu = HostdSystemTelemetryCollector::ParseNvidiaSmiQueryOutput(
      "0, 24576, 24576, 0, 0, N/A\n");
  Expect(full_idle_gpu && full_idle_gpu->devices.front().FreeMemoryBudgetMb() == 0 &&
             full_idle_gpu->devices.front().UtilizationPercent() == 0,
         "measured zero memory or activity must survive");
  const auto partial_host = HostdSystemTelemetryCollector::ParseNvidiaSmiQueryOutput(
      "0, N/A, N/A, N/A, N/A, N/A\n1, 24576, 4096, 20480, N/A, N/A\n");
  Expect(partial_host && !partial_host->degraded &&
             !partial_host->devices.front().FreeMemoryBudgetMb() &&
             partial_host->devices.back().FreeMemoryBudgetMb() == 20480 &&
             !partial_host->devices.back().UtilizationPercent(),
         "one incomplete GPU must not hide a measured budget on another GPU");

  const auto legacy = naim::DeserializeGpuTelemetryJson(
      R"({"contract_version":1,"source":"nvml","devices":[
      {"gpu_device":"0","total_vram_mb":0,"used_vram_mb":0,"free_vram_mb":0,"gpu_utilization_pct":0},
      {"gpu_device":"1","total_vram_mb":16384,"used_vram_mb":4096,"free_vram_mb":12288,"gpu_utilization_pct":0}]})");
  const auto decoded = naim::DeserializeGpuTelemetryJson(naim::SerializeGpuTelemetryJson(legacy));
  Expect(!decoded.devices.front().FreeMemoryBudgetMb() &&
             !decoded.devices.front().UtilizationPercent() &&
             decoded.devices.back().FreeMemoryBudgetMb() == 12288 &&
             !decoded.devices.back().UtilizationPercent(),
         "legacy NVML must retain only consistent memory evidence");

  const auto missing_memory = naim::DeserializeGpuTelemetryJson(
      R"({"contract_version":1,"devices":[
      {"gpu_device":"0","total_vram_mb":16384,"free_vram_mb":16384},
      {"gpu_device":"1","total_vram_mb":16384,"used_vram_mb":16384},
      {"gpu_device":"2","total_vram_mb":16384,"free_vram_mb":16384,
       "total_vram_available":true,"used_vram_available":true,"free_vram_available":true},
      {"gpu_device":"3","total_vram_mb":16384,"used_vram_mb":16384,
       "total_vram_available":true,"used_vram_available":true,"free_vram_available":true}]})");
  Expect(!missing_memory.devices[0].FreeMemoryBudgetMb() &&
             !missing_memory.devices[1].FreeMemoryBudgetMb(),
         "legacy telemetry must not infer the budget from an incomplete sample");
  Expect(!missing_memory.devices[2].used_vram_available &&
             missing_memory.devices[2].FreeMemoryBudgetMb() == 16384,
         "an explicit flag must not invent used VRAM when total and free VRAM were measured");
  Expect(!missing_memory.devices[3].free_vram_available &&
             !missing_memory.devices[3].FreeMemoryBudgetMb(),
         "an explicit flag must not invent a free VRAM measurement");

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
