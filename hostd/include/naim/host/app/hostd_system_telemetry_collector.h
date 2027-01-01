#pragma once

#include <chrono>
#include <cstdint>
#include <istream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "naim/host/app/hostd_command_support.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"

namespace naim::hostd {

struct HostdCpuCounterSample {
  std::uint64_t idle = 0;
  std::uint64_t total = 0;
};

class HostdSystemTelemetryCollector final {
 public:
  naim::GpuTelemetrySnapshot CollectGpuTelemetry(
      const naim::DesiredState& state,
      const std::string& node_name,
      const std::vector<naim::RuntimeProcessStatus>& instance_statuses) const;

  static std::optional<naim::GpuTelemetrySnapshot>
  ParseNvidiaSmiQueryOutput(const std::string& output);

  static void ApplyNvidiaSharedMemoryObservation(
      naim::GpuTelemetrySnapshot& snapshot, const std::string& gpu_query,
      std::istream& meminfo);

  naim::DiskTelemetrySnapshot CollectDiskTelemetry(
      const naim::DesiredState& state,
      const std::string& node_name) const;

  naim::DiskTelemetryRecord BuildStorageRootTelemetry(
      const std::string& node_name,
      const std::string& storage_root) const;

  naim::CpuTelemetrySnapshot CollectCpuTelemetry() const;
  naim::NetworkTelemetrySnapshot CollectNetworkTelemetry(
      const std::string& state_root) const;

 private:
  // The GPU telemetry without the backend of the hostd build.
  naim::GpuTelemetrySnapshot CollectBackendGpuTelemetry(
      const naim::DesiredState& state,
      const std::string& node_name,
      const std::vector<naim::RuntimeProcessStatus>& instance_statuses) const;

  void CollectBlockDeviceStats(
    naim::DiskTelemetryRecord& record,
    const std::string& source) const;


  std::vector<std::string> splitCsvRow(
    const std::string& line) const;

  void populateGpuProcessesFromNvidiaSMI(
    naim::GpuTelemetrySnapshot* snapshot,
    const std::vector<RuntimeProcessStatus> &instance_statuses) const;

  std::optional<naim::GpuTelemetrySnapshot> collectGpuTelemetryWithNvidiaSMI(
    const naim::DesiredState& state,
    const std::string& node_name,
    const std::vector<naim::RuntimeProcessStatus>& instance_statuses) const;

#ifdef NAIM_RUNTIME_CUDA
  std::optional<naim::GpuTelemetrySnapshot> collectGpuTelemetryWithNVML(
    const naim::DesiredState& state,
    const std::string& node_name) const;
#endif

#ifdef NAIM_RUNTIME_VULKAN
  std::optional<naim::GpuTelemetrySnapshot> collectGpuTelemetryWithVulkanAPI() const;
#endif

#ifdef NAIM_RUNTIME_ROCM
  std::optional<naim::GpuTelemetrySnapshot> collectGpuTelemetryWithROCm() const;
#endif


  HostdCommandSupport command_support_;
  mutable std::optional<HostdCpuCounterSample> last_cpu_sample_;
  mutable std::mutex gpu_identity_cache_mutex_;
  mutable std::map<std::string, std::string> gpu_identity_cache_;
  mutable std::chrono::steady_clock::time_point gpu_identity_cache_expires_at_;
};

}  // namespace naim::hostd
