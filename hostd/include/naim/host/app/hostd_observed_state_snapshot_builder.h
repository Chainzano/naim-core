#pragma once

#include <optional>
#include <string>

#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_local_runtime_state_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_runtime_telemetry_support.h"
#include "naim/host/app/hostd_system_telemetry_collector.h"
#include "naim/state/sqlite_store.h"

namespace naim::hostd {

class HostdObservedStateSnapshotBuilder final {
 public:
  HostdObservedStateSnapshotBuilder(
      const HostdLocalStateRepository& local_state_repository,
      const HostdLocalRuntimeStateSupport& local_runtime_state_support,
      const HostdRuntimeTelemetrySupport& runtime_telemetry_support,
      const HostdSystemTelemetryCollector& system_telemetry_collector);

  naim::HostObservation BuildObservedStateSnapshot(
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      naim::HostObservationStatus status,
      const std::string& status_message,
      const std::optional<int>& assignment_id = std::nullopt) const;
  naim::HostTelemetryFrame BuildTelemetryFrame(
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      int interval_ms,
      int ttl_ms,
      bool include_slow_lane) const;

 private:
  const HostdLocalStateRepository& local_state_repository_;
  const HostdLocalRuntimeStateSupport& local_runtime_state_support_;
  const HostdRuntimeTelemetrySupport& runtime_telemetry_support_;
  const HostdSystemTelemetryCollector& system_telemetry_collector_;
};

}  // namespace naim::hostd
