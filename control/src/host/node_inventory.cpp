#include "naim/control/host/node_inventory.h"

#include <nlohmann/json.hpp>

#include "naim/runtime/runtime_status.h"

namespace naim::controller {

NodeInventory NodeInventory::Read(const naim::RegisteredHostRecord& host,
                                  const std::optional<naim::HostObservation>& observation) {
  NodeInventory summary;
  const auto capabilities = nlohmann::json::parse(host.capabilities_json, nullptr, false);
  if (capabilities.is_object() && capabilities.contains("storage_root") &&
      capabilities["storage_root"].is_string()) {
    summary.storage_root = capabilities["storage_root"].get<std::string>();
  }
  if (observation.has_value()) {
    if (!observation->gpu_telemetry_json.empty()) {
      summary.gpu_count = static_cast<int>(
          naim::DeserializeGpuTelemetryJson(observation->gpu_telemetry_json).devices.size());
    }
    if (!observation->cpu_telemetry_json.empty()) {
      summary.total_memory_bytes =
          naim::DeserializeCpuTelemetryJson(observation->cpu_telemetry_json).total_memory_bytes;
    }
    if (!observation->disk_telemetry_json.empty()) {
      const auto disk = naim::DeserializeDiskTelemetryJson(observation->disk_telemetry_json);
      // The authenticated current inventory overrides the initial registration path.
      for (const auto& item : disk.items) {
        if (item.disk_name == "storage-root" && !item.mount_point.empty()) {
          summary.storage_root = item.mount_point;
          break;
        }
      }
      for (const auto& item : disk.items) {
        if (item.disk_name == "storage-root" ||
            (!summary.storage_root.empty() && item.mount_point == summary.storage_root)) {
          summary.storage_total_bytes = item.total_bytes;
          summary.storage_free_bytes = item.free_bytes;
          summary.has_storage_capacity = item.total_bytes > 0;
          if (summary.storage_root.empty()) {
            summary.storage_root = item.mount_point;
          }
          break;
        }
      }
    }
  }
  return summary;
}

}  // namespace naim::controller
