#include "naim/control/telemetry/telemetry_live_store.h"

#include <algorithm>
#include <utility>

#include "naim/control/telemetry/telemetry_live_store_services.h"
#include "naim/control/telemetry/telemetry_live_store_state.h"
#include "naim/control/telemetry/telemetry_state_types.h"

namespace naim::controller {
namespace {

bool IsFutureSequence(std::uint64_t sequence, std::uint64_t now_ms) {
  constexpr std::uint64_t tolerance_ms = 1000;
  return sequence > now_ms && sequence - now_ms > tolerance_ms;
}

}  // namespace

TelemetryLiveStore::TelemetryLiveStore()
    : state_(std::make_unique<TelemetryLiveStoreState>()),
      services_(std::make_unique<TelemetryLiveStoreServices>()) {}

TelemetryLiveStore::~TelemetryLiveStore() = default;

void TelemetryLiveStore::ConfigurePersistence(
    const std::string& db_path,
    const std::size_t retention_capacity) {
  std::lock_guard<std::mutex> lock(mutex_);
  ConfigurePersistenceLocked(db_path, retention_capacity);
}

void TelemetryLiveStore::Configure(const std::string& db_path,
                                   const TelemetrySettings& settings) {
  const auto retention = services_->operational_config.NormalizeRetention(settings.retention);
  ConfigureOperationalPolicy(retention, settings.thresholds);
  ConfigurePersistence(db_path, retention.durable_history_capacity);
}

void TelemetryLiveStore::ConfigureOperationalPolicy(
    RetentionConfig retention,
    AlertThresholds thresholds) {
  std::lock_guard<std::mutex> lock(mutex_);
  state_->retention = services_->operational_config.NormalizeRetention(retention);
  state_->thresholds = thresholds;
  services_->ring_buffer.ApplyHotRetention(
      state_->nodes,
      state_->dropped_frames_total,
      state_->retention);
}

void TelemetryLiveStore::ResetForTests() {
  std::lock_guard<std::mutex> lock(mutex_);
  state_->nodes.clear();
  live_nodes_.clear();
  state_->latest_sequence = 0;
  state_->dropped_frames_total = 0;
  state_->retention = RetentionConfig{};
  state_->thresholds = AlertThresholds{};
  state_->persistence = TelemetryPersistenceState{};
  state_->streams = TelemetryStreamMetrics{};
}

bool TelemetryLiveStore::Upsert(naim::HostTelemetryFrame frame) {
  if (frame.node_name.empty()) {
    return false;
  }
  frame = services_->frame_normalizer.Normalize(std::move(frame));
  std::lock_guard<std::mutex> lock(mutex_);
  const bool updated = UpsertInMemoryLocked(frame);
  if (updated) {
    live_nodes_.insert(frame.node_name);
    services_->persistence_repository.PersistFrame(state_->persistence, frame);
  }
  return updated;
}

TelemetryLiveStore::ReplicaStatusLookup TelemetryLiveStore::LatestReplicaStatus(
    const std::string& node_name,
    const std::string& plane_name,
    const std::string& instance_name) const {
  if (node_name.empty() || plane_name.empty() || instance_name.empty()) {
    return {};
  }

  std::lock_guard<std::mutex> lock(mutex_);
  const auto node = std::find_if(
      state_->nodes.begin(), state_->nodes.end(),
      [&](const TelemetryNodeBuffer& buffer) {
        return buffer.latest.node_name == node_name;
      });
  if (node == state_->nodes.end()) {
    return {};
  }

  const auto& frame = node->latest;
  ReplicaStatusLookup result{frame.sequence, std::nullopt};
  // Full frames also carry a new snapshot of the fast runtime fields.
  if ((frame.lane != "fast" && frame.lane != "full") ||
      frame.sequence == 0 || frame.ttl_ms <= 0) {
    return result;
  }
  const auto now_ms = services_->clock.CurrentUnixMillis();
  const bool expired = frame.sequence <= now_ms &&
                       now_ms - frame.sequence >= static_cast<std::uint64_t>(frame.ttl_ms);
  if (IsFutureSequence(frame.sequence, now_ms)) {
    return {};
  }

  const naim::RuntimeProcessStatus* match = nullptr;
  for (const auto& status : frame.instance_runtime) {
    if (status.node_name != node_name || status.plane_name != plane_name ||
        status.instance_name != instance_name || status.instance_role != "infer") {
      continue;
    }
    if (match != nullptr) {
      return result;
    }
    match = &status;
  }
  if (match == nullptr || !match->replica_health.has_value()) {
    return result;
  }
  // The host timestamps the frame before reading its process snapshots.
  // A probe that finished during collection can be newer than the frame.
  if (match->replica_health->observed_at_unix_ms > 0) {
    result.inventory_cutoff_ms = std::max(
        frame.sequence, static_cast<std::uint64_t>(match->replica_health->observed_at_unix_ms));
  }
  // Replayed frames can invalidate older inventory but cannot enable routing.
  if (!expired && live_nodes_.contains(node_name)) {
    result.process = *match;
  }
  return result;
}

nlohmann::json TelemetryLiveStore::BuildSnapshot(
    const std::optional<std::string>& plane_name,
    const int history_seconds) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return services_->snapshot_builder.BuildSnapshot(
      state_->nodes,
      state_->retention,
      state_->thresholds,
      state_->persistence,
      state_->streams,
      state_->latest_sequence,
      state_->dropped_frames_total,
      plane_name,
      history_seconds,
      services_->clock.CurrentUnixMillis());
}

namespace {

struct WorkloadAccumulator {
  float cpu_sum = 0;
  int cpu_count = 0;
  float gpu_sum = 0;
  int gpu_count = 0;
  float disk_sum = 0;
  int disk_count = 0;
};

// Accumulates one node's dimension utilization into `acc`. A dimension whose
// denominator is zero (no usable telemetry) is skipped entirely, so no
// NaN/inf can be produced and missing data never counts as zero load in the
// average.
void AccumulateNodeWorkload(const naim::HostTelemetryFrame& frame,
                            WorkloadAccumulator* acc) {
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

naim::HostTotalTelemetryFrame FrameFromAccumulator(
    const WorkloadAccumulator& acc) {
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

}  // namespace

// Semantics (all values are 0..1; see the declaration in the header):
//   cpu   = memory pressure (1 - available/total), averaged over nodes
//           that report memory totals
//   gpu   = VRAM utilization (used/total), averaged over GPU devices
//           that report VRAM totals
//   disk  = disk utilization (used/total), averaged over disks that report
//           byte totals
//   min/max = min/max over {cpu, gpu, disk}
// Dimensions with no usable telemetry are skipped (never NaN/inf). A zero
// result therefore means "no data", not "no load"; consumers that must
// distinguish the two should consult the node's telemetry health/freshness.
naim::HostTotalTelemetryFrame TelemetryLiveStore::BuildTotalWorkload() const {
  WorkloadAccumulator acc;

  std::lock_guard<std::mutex> lock(mutex_);

  for (const auto& node: state_->nodes) {
    AccumulateNodeWorkload(node.latest, &acc);
  }

  return FrameFromAccumulator(acc);
}

std::optional<naim::HostTotalTelemetryFrame>
TelemetryLiveStore::BuildNodeWorkload(const std::string& node_name) const {
  std::lock_guard<std::mutex> lock(mutex_);

  for (const auto& node: state_->nodes) {
    if (node.latest.node_name != node_name)
      continue;
    WorkloadAccumulator acc;
    AccumulateNodeWorkload(node.latest, &acc);
    return FrameFromAccumulator(acc);
  }

  return std::nullopt;
}

nlohmann::json TelemetryLiveStore::BuildHealth(
    const std::optional<std::string>& plane_name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return services_->health_builder.BuildHealth(
      state_->nodes,
      state_->retention,
      state_->thresholds,
      state_->persistence,
      state_->streams,
      state_->latest_sequence,
      state_->dropped_frames_total,
      plane_name,
      services_->clock.CurrentUnixMillis());
}

std::string TelemetryLiveStore::BuildOpenMetrics(
    const std::optional<std::string>& plane_name) const {
  return services_->open_metrics_exporter.Build(BuildHealth(plane_name), plane_name);
}

std::vector<naim::HostTelemetryFrame> TelemetryLiveStore::LoadFramesAfter(
    const std::uint64_t sequence,
    const std::optional<std::string>& plane_name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return services_->ring_buffer.LoadFramesAfter(
      state_->nodes,
      state_->retention,
      sequence,
      plane_name);
}

TelemetryLiveStore::StreamDelta TelemetryLiveStore::LoadStreamDeltaAfter(
    const std::uint64_t sequence,
    const std::optional<std::string>& plane_name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return services_->ring_buffer.LoadStreamDeltaAfter(
      state_->nodes,
      state_->retention,
      state_->latest_sequence,
      state_->dropped_frames_total,
      sequence,
      plane_name);
}

std::uint64_t TelemetryLiveStore::LatestSequence() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_->latest_sequence;
}

void TelemetryLiveStore::RecordStreamOpened(const std::string& stream_name) {
  std::lock_guard<std::mutex> lock(mutex_);
  services_->stream_metrics_service.RecordOpened(state_->streams, stream_name);
}

void TelemetryLiveStore::RecordStreamClosed(const std::string& stream_name) {
  std::lock_guard<std::mutex> lock(mutex_);
  services_->stream_metrics_service.RecordClosed(state_->streams, stream_name);
}

void TelemetryLiveStore::RecordStreamReplayRequired(const std::string& stream_name) {
  std::lock_guard<std::mutex> lock(mutex_);
  services_->stream_metrics_service.RecordReplayRequired(state_->streams, stream_name);
}

void TelemetryLiveStore::RecordStreamSendFailure(const std::string& stream_name) {
  std::lock_guard<std::mutex> lock(mutex_);
  services_->stream_metrics_service.RecordSendFailure(state_->streams, stream_name);
}

bool TelemetryLiveStore::UpsertInMemoryLocked(naim::HostTelemetryFrame frame) {
  // Reject clock jumps before ordering both live and restored frames.
  // Otherwise the next valid sequence would be rejected as out of order.
  if (IsFutureSequence(frame.sequence, services_->clock.CurrentUnixMillis())) {
    return false;
  }
  return services_->ring_buffer.Upsert(
      state_->nodes,
      state_->latest_sequence,
      state_->dropped_frames_total,
      state_->retention,
      std::move(frame));
}

void TelemetryLiveStore::ConfigurePersistenceLocked(
    const std::string& db_path,
    const std::size_t retention_capacity) {
  live_nodes_.clear();
  services_->persistence_repository.Configure(
      state_->persistence,
      db_path,
      retention_capacity,
      state_->retention.hot_history_capacity,
      [this](naim::HostTelemetryFrame frame) {
        frame = services_->frame_normalizer.Normalize(std::move(frame));
        UpsertInMemoryLocked(std::move(frame));
      });
}

}  // namespace naim::controller
