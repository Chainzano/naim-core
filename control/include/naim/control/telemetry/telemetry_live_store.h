#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/telemetry/telemetry_live_store_types.h"
#include "naim/control/telemetry/telemetry_settings.h"
#include "naim/control/telemetry/telemetry_state_types.h"
#include "naim/runtime/runtime_status.h"

namespace naim::controller {

class TelemetryLiveStoreServices;
class TelemetryLiveStoreState;

class TelemetryLiveStore final {
 public:
  using RetentionConfig = TelemetryRetentionConfig;
  using AlertThresholds = TelemetryAlertThresholds;
  using StreamDelta = TelemetryStreamDelta;

  TelemetryLiveStore();
  ~TelemetryLiveStore();

  void ConfigurePersistence(
      const std::string& db_path,
      std::size_t retention_capacity = 9600);
  void Configure(const std::string& db_path, const TelemetrySettings& settings);
  void ConfigureOperationalPolicy(
      RetentionConfig retention,
      AlertThresholds thresholds);
  void ResetForTests();

  bool Upsert(naim::HostTelemetryFrame frame);
  struct ReplicaStatusLookup {
    // Only an inventory probe newer than this time may replace a lost frame.
    std::uint64_t inventory_cutoff_ms = 0;
    std::optional<naim::RuntimeProcessStatus> process;
  };
  ReplicaStatusLookup LatestReplicaStatus(
      const std::string& node_name,
      const std::string& plane_name,
      const std::string& instance_name) const;
  std::optional<naim::GpuTelemetrySnapshot> LatestGpuObservation(
      const std::string& node_name) const;
  nlohmann::json BuildSnapshot(
      const std::optional<std::string>& plane_name,
      int history_seconds) const;

  // Aggregate workload over every node currently in the live store.
  //
  // Semantics (all values are 0..1):
  //   cpu   = mean memory pressure (1 - available/total) over nodes that
  //           report memory totals
  //   gpu   = mean VRAM utilization (used/total) over GPU devices that
  //           report VRAM totals
  //   disk  = mean disk utilization (used/total) over disks that report
  //           byte totals
  //   min/max = min/max over {cpu, gpu, disk}
  //
  // Dimensions whose denominator is zero are skipped, so the result is never
  // NaN/inf. A zero value means "no data", not "no load"; consumers that must
  // distinguish the two should consult the node's telemetry health/freshness
  // (see the node freshness policy).
  naim::HostTotalTelemetryFrame
  BuildTotalWorkload() const;
  // Workload of a single node (same shape and semantics as
  // BuildTotalWorkload, computed for one node only). Returns nullopt when
  // the node is not present in the live store.
  std::optional<naim::HostTotalTelemetryFrame>
  BuildNodeWorkload(const std::string& node_name) const;
  nlohmann::json BuildHealth(
      const std::optional<std::string>& plane_name) const;
  std::string BuildOpenMetrics(
      const std::optional<std::string>& plane_name) const;
  std::vector<naim::HostTelemetryFrame> LoadFramesAfter(
      std::uint64_t sequence,
      const std::optional<std::string>& plane_name) const;
  StreamDelta LoadStreamDeltaAfter(
      std::uint64_t sequence,
      const std::optional<std::string>& plane_name) const;
  std::uint64_t LatestSequence() const;
  void RecordStreamOpened(const std::string& stream_name);
  void RecordStreamClosed(const std::string& stream_name);
  void RecordStreamReplayRequired(const std::string& stream_name);
  void RecordStreamSendFailure(const std::string& stream_name);

 private:
  bool UpsertInMemoryLocked(naim::HostTelemetryFrame frame);
  void ConfigurePersistenceLocked(
      const std::string& db_path,
      std::size_t retention_capacity);

  mutable std::mutex mutex_;
  std::unordered_set<std::string> live_nodes_;
  std::unique_ptr<TelemetryLiveStoreState> state_;
  std::unique_ptr<TelemetryLiveStoreServices> services_;
};

}  // namespace naim::controller
