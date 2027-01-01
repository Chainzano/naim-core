#include "naim/control/planning/local_node_selector.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/control/infra/controller_time_support.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"
#include "naim/control/telemetry/telemetry_live_store.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// One scripted node: aggregate workload + observed time + availability.
naim::controller::LocalNodeInput MakeInput(
    const std::string& node_name, double cpu, double gpu, double disk,
    std::int64_t observed_at_ms = 99000,
    naim::NodeAvailability availability = naim::NodeAvailability::Active) {
  naim::controller::LocalNodeInput input;
  input.node_name = node_name;
  input.workload.cpu = static_cast<float>(cpu);
  input.workload.gpu = static_cast<float>(gpu);
  input.workload.disk = static_cast<float>(disk);
  input.workload.min = static_cast<float>(std::min({cpu, gpu, disk}));
  input.workload.max = static_cast<float>(std::max({cpu, gpu, disk}));
  input.observed_at_ms = observed_at_ms;
  input.availability = availability;
  return input;
}

const naim::NodeSelectionCandidate* FindCandidate(
    const naim::NodeSelectionResult& result, const std::string& name) {
  for (const auto& candidate : result.candidates) {
    if (candidate.node_name == name) {
      return &candidate;
    }
  }
  return nullptr;
}

void TestAvailabilityMapping() {
  using naim::NodeAvailability;
  using naim::NodeSelectionAvailability;
  Expect(naim::controller::MapNodeAvailability(NodeAvailability::Active) ==
             NodeSelectionAvailability::kAvailable,
         "Active maps to kAvailable");
  Expect(naim::controller::MapNodeAvailability(NodeAvailability::Draining) ==
             NodeSelectionAvailability::kDraining,
         "Draining maps to kDraining");
  Expect(
      naim::controller::MapNodeAvailability(NodeAvailability::Unavailable) ==
          NodeSelectionAvailability::kUnavailable,
      "Unavailable maps to kUnavailable");
  std::cout << "ok: local-node-selector-availability-mapping\n";
}

void TestStateBuildNormalizes() {
  naim::controller::LocalNodeInput out_of_range;
  out_of_range.node_name = "node-a";
  out_of_range.workload.cpu = 1.5f;  // clamps to 1
  out_of_range.workload.gpu = -0.5f;  // clamps to 0
  out_of_range.workload.disk =
      std::numeric_limits<float>::quiet_NaN();  // maps to 0
  out_of_range.observed_at_ms = 39999;  // age 60001 at now 100000
  out_of_range.availability = naim::NodeAvailability::Draining;

  const naim::controller::LocalNodeInput fresh =
      MakeInput("node-b", 0.2, 0.3, 0.1, /*observed_at_ms=*/99000);

  const auto states =
      naim::controller::LocalNodeSelector{}.BuildNodeStates(
          {out_of_range, fresh}, /*now_ms=*/100000);
  Expect(states.size() == 2, "one state per input");

  const auto& a = states[0];
  Expect(a.load.node_name == "node-a", "node name carried");
  Expect(a.load.cpu == 1.0, "load clamped to 1");
  Expect(a.load.gpu == 0.0, "load clamped to 0");
  Expect(a.load.disk == 0.0, "NaN load maps to 0 (no data)");
  Expect(a.load.observed_at_ms == 39999, "observed_at carried");
  Expect(a.load.stale, "expired telemetry is stale");
  Expect(a.availability == naim::NodeSelectionAvailability::kDraining,
         "availability mapped");

  const auto& b = states[1];
  Expect(!b.load.stale, "recent telemetry is fresh");
  Expect(b.availability == naim::NodeSelectionAvailability::kAvailable,
         "default availability maps to kAvailable");
  std::cout << "ok: local-node-selector-state-build-normalizes\n";
}

void TestFreshnessClassification() {
  const std::vector<std::pair<std::int64_t, bool>> cases = {
      {99000, false},   // age 1000 -> fresh
      {40000, false},   // age exactly 60000 -> fresh (stale only when >)
      {39999, true},    // age 60001 -> stale
      {100500, false},  // slightly future (clock skew) -> fresh
      {0, true},        // not freshness-classifiable -> stale
  };
  for (const auto& [observed_at_ms, expected_stale] : cases) {
    const auto states = naim::controller::LocalNodeSelector{}.BuildNodeStates(
        {MakeInput("node-x", 0.1, 0.1, 0.1, observed_at_ms)},
        /*now_ms=*/100000);
    Expect(states.size() == 1, "state built");
    Expect(states[0].load.stale == expected_stale,
           "observed_at " + std::to_string(observed_at_ms) +
               " classifies as stale=" +
               (expected_stale ? "true" : "false"));
  }
  std::cout << "ok: local-node-selector-freshness-classifies\n";
}

void TestLeastLoadedSelected() {
  const auto inputs = {MakeInput("node-a", 0.9, 0.8, 0.7),
                       MakeInput("node-b", 0.2, 0.3, 0.1),
                       MakeInput("node-c", 0.5, 0.5, 0.5)};
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "least dominant load wins");
  const auto* a = FindCandidate(result, "node-a");
  Expect(a != nullptr &&
             a->dominant_load == static_cast<double>(0.9f),
         "candidate carries the dominant load");
  std::cout << "ok: local-node-selector-least-loaded-selected\n";
}

void TestNeverSelectsDraining() {
  // The draining node is the LEAST loaded one — availability must win.
  const auto inputs = {
      MakeInput("node-a", 0.1, 0.1, 0.1, 99000,
                naim::NodeAvailability::Draining),
      MakeInput("node-b", 0.4, 0.4, 0.4),
  };
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "another node is selectable");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "draining node is never selected");
  const auto* a = FindCandidate(result, "node-a");
  Expect(a != nullptr &&
             a->exclusion_reason == naim::NodeExclusionReason::kDraining,
         "draining reason recorded");
  std::cout << "ok: local-node-selector-never-selects-draining\n";
}

void TestNeverSelectsUnavailable() {
  const auto inputs = {
      MakeInput("node-a", 0.1, 0.1, 0.1, 99000,
                naim::NodeAvailability::Unavailable),
      MakeInput("node-b", 0.4, 0.4, 0.4),
  };
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "another node is selectable");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "unavailable node is never selected");
  const auto* a = FindCandidate(result, "node-a");
  Expect(a != nullptr &&
             a->exclusion_reason ==
                 naim::NodeExclusionReason::kUnavailable,
         "unavailable reason recorded");
  std::cout << "ok: local-node-selector-never-selects-unavailable\n";
}

void TestNeverSelectsStale() {
  // The stale node reports zero load — it must NOT be treated as free.
  const auto inputs = {
      MakeInput("node-a", 0.0, 0.0, 0.0, /*observed_at_ms=*/30000),
      MakeInput("node-b", 0.3, 0.3, 0.3, /*observed_at_ms=*/99000),
  };
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "a fresh node is still selectable");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "stale node is never selected even at zero load");
  const auto* a = FindCandidate(result, "node-a");
  Expect(a != nullptr &&
             a->exclusion_reason == naim::NodeExclusionReason::kStale,
         "stale reason recorded");
  std::cout << "ok: local-node-selector-never-selects-stale\n";
}

void TestAllButOneStaleDegrades() {
  // Two stale nodes look free; the only fresh node is heavily loaded.
  // Selection must degrade to the one trustworthy node.
  const auto inputs = {
      MakeInput("node-a", 0.9, 0.9, 0.9, /*observed_at_ms=*/99000),
      MakeInput("node-b", 0.0, 0.0, 0.0, /*observed_at_ms=*/20000),
      MakeInput("node-c", 0.0, 0.0, 0.0, /*observed_at_ms=*/0),
  };
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "degraded selection still succeeds");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-a",
         "only fresh node is selected despite high load");
  Expect(!result.reason.empty(), "reason is populated");
  std::cout << "ok: local-node-selector-all-but-one-stale-degrades\n";
}

void TestAllStaleNoEligible() {
  const auto inputs = {
      MakeInput("node-a", 0.0, 0.0, 0.0, /*observed_at_ms=*/10000),
      MakeInput("node-b", 0.0, 0.0, 0.0, /*observed_at_ms=*/0),
  };
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "no fresh node means no eligible node");
  Expect(!result.selected_node.has_value(), "nothing selected");
  Expect(result.reason.find("stale") != std::string::npos,
         "reason explains the staleness");
  Expect(result.candidates.size() == 2, "every node still listed");
  std::cout << "ok: local-node-selector-all-stale-no-eligible\n";
}

void TestTieBreakDeterministic() {
  // Same dominant load (0.4): node-a min 0.2, node-b min 0.1,
  // node-c min 0.1. Expected winner: node-b (min, then name).
  const auto a = MakeInput("node-a", 0.4, 0.2, 0.2);
  const auto b = MakeInput("node-b", 0.4, 0.1, 0.1);
  const auto c = MakeInput("node-c", 0.1, 0.1, 0.4);
  const std::vector<std::vector<naim::controller::LocalNodeInput>> inputs = {
      {a, b, c}, {c, a, b}, {b, c, a}};
  const naim::controller::LocalNodeSelector selector;
  for (const auto& input : inputs) {
    const auto states = selector.BuildNodeStates(input, /*now_ms=*/100000);
    const auto result =
        selector.Select(naim::NodeSelectionRequest{}, states);
    Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
           "selection succeeds regardless of input order");
    Expect(result.selected_node.has_value() &&
               *result.selected_node == "node-b",
           "tie broken by min load, then node name");
  }
  std::cout << "ok: local-node-selector-tie-break-deterministic\n";
}

void TestReasonPayload() {
  // Mixed fleet: fresh light, fresh heavy, stale, draining, unavailable.
  const auto inputs = {
      MakeInput("node-b", 0.1, 0.1, 0.1, 99000),
      MakeInput("node-a", 0.8, 0.8, 0.8, 99000),
      MakeInput("node-c", 0.0, 0.0, 0.0, /*observed_at_ms=*/30000),
      MakeInput("node-d", 0.05, 0.05, 0.05, 99000,
                naim::NodeAvailability::Draining),
      MakeInput("node-e", 0.05, 0.05, 0.05, 99000,
                naim::NodeAvailability::Unavailable),
  };
  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, /*now_ms=*/100000);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);

  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "least loaded eligible node is selected");
  Expect(result.reason.find("node-b") != std::string::npos &&
             result.reason.find("0.1") != std::string::npos,
         "reason names the winner and its load");

  // The payload answers "why was X chosen / rejected" without logs:
  // every node exactly once, ranked eligible first, then the excluded
  // ones each with their cause.
  Expect(result.candidates.size() == 5, "every unique node appears once");
  Expect(result.candidates[0].node_name == "node-b" &&
             result.candidates[0].rank == 1,
         "rank 1 is the selected node");
  Expect(result.candidates[1].node_name == "node-a" &&
             result.candidates[1].rank == 2,
         "second eligible node ranked second");
  const auto* c = FindCandidate(result, "node-c");
  Expect(c != nullptr && c->rank == 0 &&
             c->exclusion_reason == naim::NodeExclusionReason::kStale,
         "stale node listed with its cause");
  const auto* d = FindCandidate(result, "node-d");
  Expect(d != nullptr && d->rank == 0 &&
             d->exclusion_reason == naim::NodeExclusionReason::kDraining,
         "draining node listed with its cause");
  const auto* e = FindCandidate(result, "node-e");
  Expect(e != nullptr && e->rank == 0 &&
             e->exclusion_reason == naim::NodeExclusionReason::kUnavailable,
         "unavailable node listed with its cause");
  std::cout << "ok: local-node-selector-reason-payload\n";
}

// --- Integration: the selector consumes the real telemetry mechanism ----

naim::HostTelemetryFrame MakeStoreFrame(const std::string& node_name,
                                        std::uint64_t sequence,
                                        const std::string& sampled_at) {
  naim::HostTelemetryFrame frame;
  frame.node_name = node_name;
  frame.node_id = node_name;
  frame.plane_name = "plane-a";
  frame.plane_id = "plane-a";
  frame.schema_version = "host.telemetry.v2";
  frame.source = "hostd";
  frame.sequence = sequence;
  frame.sampled_at = sampled_at;
  frame.collected_at = sampled_at;
  frame.monotonic_ms = sequence;
  frame.monotonic_timestamp_ms = sequence;
  frame.lane = "fast";
  return frame;
}

void SetMemory(naim::HostTelemetryFrame* frame, std::uint64_t total,
               std::uint64_t available) {
  frame->cpu.total_memory_bytes = total;
  frame->cpu.available_memory_bytes = available;
  frame->cpu.used_memory_bytes = total >= available ? total - available : 0;
}

void AddGpu(naim::HostTelemetryFrame* frame, int total_vram_mb,
            int used_vram_mb) {
  naim::GpuDeviceTelemetry gpu;
  gpu.gpu_device = "0";
  gpu.total_vram_mb = total_vram_mb;
  gpu.used_vram_mb = used_vram_mb;
  gpu.free_vram_mb =
      total_vram_mb >= used_vram_mb ? total_vram_mb - used_vram_mb : 0;
  frame->gpu.devices.push_back(gpu);
}

void AddDisk(naim::HostTelemetryFrame* frame, std::uint64_t total_bytes,
             std::uint64_t used_bytes) {
  naim::DiskTelemetryRecord disk;
  disk.disk_name = "root";
  disk.plane_name = "plane-a";
  disk.node_name = frame->node_name;
  disk.mount_point = "/";
  disk.runtime_state = "mounted";
  disk.health = "healthy";
  disk.total_bytes = total_bytes;
  disk.used_bytes = used_bytes;
  disk.free_bytes = total_bytes >= used_bytes ? total_bytes - used_bytes : 0;
  frame->disk.items.push_back(disk);
}

void TestTelemetryStoreIntegration() {
  naim::controller::TelemetryLiveStore store;
  store.ResetForTests();

  const auto now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  const auto now_ts = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();

  // node-a: fresh, heavily loaded. node-b: fresh, light. node-c: light but
  // its telemetry is 300 s old — stale.
  auto frame_a = MakeStoreFrame("node-a", 1, now_ts);
  SetMemory(&frame_a, 10000, 1000);  // 90% memory pressure
  AddGpu(&frame_a, 1000, 800);       // 80% VRAM
  AddDisk(&frame_a, 100, 70);        // 70% disk
  auto frame_b = MakeStoreFrame("node-b", 1, now_ts);
  SetMemory(&frame_b, 10000, 8000);  // 20%
  AddGpu(&frame_b, 1000, 100);       // 10%
  AddDisk(&frame_b, 100, 10);        // 10%
  auto frame_c = MakeStoreFrame(
      "node-c", 1,
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-300));
  SetMemory(&frame_c, 10000, 9000);  // 10%
  AddGpu(&frame_c, 1000, 100);
  AddDisk(&frame_c, 100, 10);
  Expect(store.Upsert(frame_a), "node-a frame stored");
  Expect(store.Upsert(frame_b), "node-b frame stored");
  Expect(store.Upsert(frame_c), "node-c frame stored");

  // Producer step from the live store: per-node workload (task 01) +
  // observed_at derived from the frame's sampled_at via the controller
  // time support.
  const auto frames = store.LoadFramesAfter(0, std::nullopt);
  std::map<std::string, naim::HostTelemetryFrame> latest;
  for (const auto& frame : frames) {
    latest[frame.node_name] = frame;
  }
  std::vector<naim::controller::LocalNodeInput> inputs;
  for (const auto& node_name : {"node-a", "node-b", "node-c"}) {
    naim::controller::LocalNodeInput input;
    input.node_name = node_name;
    const auto workload = store.BuildNodeWorkload(node_name);
    Expect(workload.has_value(),
           std::string("workload present for ") + node_name);
    input.workload = *workload;
    const auto age = naim::controller::ControllerTimeSupport::TimestampAgeSeconds(
        latest.at(node_name).sampled_at);
    Expect(age.has_value(),
           std::string("sampled_at parseable for ") + node_name);
    input.observed_at_ms = now_ms - *age * 1000;
    input.availability = naim::NodeAvailability::Active;
    inputs.push_back(std::move(input));
  }

  const naim::controller::LocalNodeSelector selector;
  const auto states = selector.BuildNodeStates(inputs, now_ms);
  const auto result =
      selector.Select(naim::NodeSelectionRequest{}, states);

  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection over real telemetry succeeds");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "least loaded fresh node wins over loaded-fresh and light-stale");
  const auto* c = FindCandidate(result, "node-c");
  Expect(c != nullptr &&
             c->exclusion_reason == naim::NodeExclusionReason::kStale,
         "stale node is excluded with a reason");

  // The hand-off value (pinned node) works on the same states.
  naim::NodeSelectionRequest pin;
  pin.pinned_node_name = "node-a";
  const auto pinned = selector.Select(pin, states);
  Expect(pinned.outcome == naim::NodeSelectionOutcome::kSelected &&
             pinned.selected_node.has_value() &&
             *pinned.selected_node == "node-a",
         "pinned node is selected from the same states");
  std::cout << "ok: local-node-selector-telemetry-store-integration\n";
}

}  // namespace

// --- SelectHost: the concrete placement-flow entry point (task 07) -----
//
// These tests exercise the self-service path: the selector loads host
// observations + availability overrides from a real (temporary) controller
// store, rebuilds the allocation ledger from the desired state, and picks
// the least-loaded eligible host.

std::string MakeTempDbPath(const std::string& name) {
  const auto directory =
      std::filesystem::temp_directory_path() / "naim-local-node-selector-tests";
  std::filesystem::create_directories(directory);
  return (directory / ("selector-" + name + ".sqlite")).string();
}

// UpsertHostObservation stamps heartbeat_at = CURRENT_TIMESTAMP (the store
// records when the CONTROLLER last saw the host — the production freshness
// signal), so a stale heartbeat must be rewritten after the round-trip.
void RewindHostHeartbeat(const std::string& db_path,
                         const std::string& node_name,
                         const std::string& heartbeat_at) {
  sqlite3* db = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK,
         "failed to open db for heartbeat rewind");
  char* error_message = nullptr;
  const int rc = sqlite3_exec(
      db,
      ("UPDATE host_observations SET heartbeat_at = '" + heartbeat_at +
       "' WHERE node_name = '" + node_name + "';")
          .c_str(),
      nullptr, nullptr, &error_message);
  Expect(rc == SQLITE_OK,
         std::string("heartbeat rewind failed: ") +
             (error_message ? error_message : "?"));
  sqlite3_free(error_message);
  sqlite3_close(db);
}

struct StoreHostGpuSpec {
  int total_vram_mb;
  int used_vram_mb;
  int utilization_pct;
};

naim::HostObservation MakeHostObservation(
    const std::string& node_name, const std::string& heartbeat_at,
    const std::vector<std::pair<std::string, StoreHostGpuSpec>>& gpus) {
  naim::HostObservation observation;
  observation.node_name = node_name;
  observation.plane_name = "selector-plane";
  observation.status = naim::HostObservationStatus::Applied;
  observation.heartbeat_at = heartbeat_at;
  naim::GpuTelemetrySnapshot telemetry;
  telemetry.source = "test";
  telemetry.backend = "cuda";
  telemetry.collected_at = heartbeat_at;
  for (const auto& [device, spec] : gpus) {
    naim::GpuDeviceTelemetry device_telemetry;
    device_telemetry.gpu_device = device;
    device_telemetry.total_vram_mb = spec.total_vram_mb;
    device_telemetry.used_vram_mb = spec.used_vram_mb;
    device_telemetry.free_vram_mb =
        spec.total_vram_mb >= spec.used_vram_mb
            ? spec.total_vram_mb - spec.used_vram_mb
            : 0;
    device_telemetry.gpu_utilization_pct = spec.utilization_pct;
    device_telemetry.total_vram_available = true;
    device_telemetry.used_vram_available = true;
    device_telemetry.free_vram_available = true;
    device_telemetry.utilization_available = true;
    telemetry.devices.push_back(device_telemetry);
  }
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(telemetry);
  return observation;
}

naim::NodeInventory MakeStoreHost(
    const std::string& name, const std::vector<std::string>& gpu_devices,
    int memory_mb,
    naim::HostExecutionMode execution_mode = naim::HostExecutionMode::Mixed) {
  naim::NodeInventory node;
  node.name = name;
  node.platform = "linux";
  node.execution_mode = execution_mode;
  for (const auto& device : gpu_devices) {
    node.gpu_devices.push_back(device);
    node.gpu_memory_mb[device] = memory_mb;
  }
  return node;
}

// A worker to be auto-placed, or (with node_name + gpu_device) a worker that
// is already placed and therefore part of the allocation ledger.
naim::InstanceSpec MakeStoreWorker(const std::string& name,
                                   const std::string& node_name = "",
                                   const std::string& gpu_device = "") {
  naim::InstanceSpec worker;
  worker.name = name;
  worker.role = naim::InstanceRole::Worker;
  worker.node_name = node_name;
  worker.placement_mode = naim::PlacementMode::Auto;
  if (!gpu_device.empty()) {
    worker.gpu_device = gpu_device;
    worker.gpu_fraction = 1.0;
  }
  return worker;
}

std::optional<std::string> RunSelectHost(
    const std::string& name,
    const std::vector<naim::NodeInventory>& hosts,
    const std::vector<naim::InstanceSpec>& workers,
    const std::function<void(naim::ControllerStore&)>& seed_store,
    const std::function<void(const std::string&)>& post_seed = nullptr) {
  const auto db_path = MakeTempDbPath(name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  for (const auto& node : hosts) {
    naim::RegisteredHostRecord host;
    host.node_name = node.name;
    host.registration_state = "registered";
    host.session_state = "connected";
    host.last_heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
    store.UpsertRegisteredHost(host);
  }
  if (seed_store) {
    seed_store(store);
  }
  if (post_seed) {
    post_seed(db_path);
  }
  naim::DesiredState desired_state;
  desired_state.plane_name = "selector-plane";
  desired_state.nodes = hosts;
  desired_state.instances = workers;
  const naim::controller::LocalNodeSelector selector;
  const auto selected =
      selector.SelectHost(store, desired_state, workers.front());
  std::filesystem::remove(db_path);
  return selected;
}

std::string DescribeSelection(const std::optional<std::string>& selected) {
  return selected ? *selected : std::string("<none>");
}

void TestSelectHostLeastLoadedFromStore() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto selected = RunSelectHost(
      "least-loaded",
      {MakeStoreHost("host-a", {"0"}, 16384), MakeStoreHost("host-b", {"0"}, 16384)},
      {MakeStoreWorker("w1")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 11468, 70}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
      });
  Expect(selected.has_value() && *selected == "host-b",
         "least-loaded host-b expected, got " + DescribeSelection(selected));
  std::cout << "ok: local-node-selector-select-host-least-loaded\n";
}

void TestSelectHostAllStaleNoEligible() {
  const auto stale =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-300);
  const auto selected = RunSelectHost(
      "all-stale",
      {MakeStoreHost("host-a", {"0"}, 16384), MakeStoreHost("host-b", {"0"}, 16384)},
      {MakeStoreWorker("w1")},
      [&stale](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", stale, {{"0", {16384, 8192, 50}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", stale, {{"0", {16384, 1638, 10}}}));
      },
      [&stale](const std::string& db_path) {
        RewindHostHeartbeat(db_path, "host-a", stale);
        RewindHostHeartbeat(db_path, "host-b", stale);
      });
  Expect(!selected.has_value(),
         "no eligible host expected when all are stale, got " +
             DescribeSelection(selected));
  std::cout << "ok: local-node-selector-select-host-all-stale\n";
}

void TestSelectHostDrainingExcluded() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto selected = RunSelectHost(
      "draining",
      {MakeStoreHost("host-a", {"0"}, 16384), MakeStoreHost("host-b", {"0"}, 16384)},
      {MakeStoreWorker("w1")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 11468, 70}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
        naim::NodeAvailabilityOverride override_record;
        override_record.node_name = "host-b";
        override_record.availability = naim::NodeAvailability::Draining;
        store.UpsertNodeAvailabilityOverride(override_record);
      });
  Expect(selected.has_value() && *selected == "host-a",
         "draining host-b must be excluded, got " + DescribeSelection(selected));
  std::cout << "ok: local-node-selector-select-host-draining-excluded\n";
}

void TestSelectHostCapabilityFiltering() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto selected = RunSelectHost(
      "capability",
      // host-a is completely free but InferOnly: a Worker must not be routed
      // there, so the busier Mixed host-b wins.
      {MakeStoreHost("host-a", {"0"}, 16384, naim::HostExecutionMode::InferOnly),
       MakeStoreHost("host-b", {"0"}, 16384)},
      {MakeStoreWorker("w1")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 0, 0}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
      });
  Expect(selected.has_value() && *selected == "host-b",
         "InferOnly host-a must be filtered out, got " +
             DescribeSelection(selected));
  std::cout << "ok: local-node-selector-select-host-capability-filtering\n";
}

void TestSelectHostAllocationLedger() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto selected = RunSelectHost(
      "ledger",
      {MakeStoreHost("host-a", {"0"}, 16384), MakeStoreHost("host-b", {"0"}, 16384)},
      // w1 is auto-placed; w0 is already placed on host-a's only GPU, so the
      // ledger gives host-a a pressure of 1.0 even though its telemetry is
      // completely free.
      {MakeStoreWorker("w1"), MakeStoreWorker("w0", "host-a", "0")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 0, 0}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
      });
  Expect(selected.has_value() && *selected == "host-b",
         "ledger pressure must beat free telemetry, got " +
             DescribeSelection(selected));
  std::cout << "ok: local-node-selector-select-host-allocation-ledger\n";
}

void TestSelectHostNoObservations() {
  const auto selected = RunSelectHost(
      "no-observations",
      {MakeStoreHost("host-a", {"0"}, 16384), MakeStoreHost("host-b", {"0"}, 16384)},
      {MakeStoreWorker("w1")},
      nullptr);
  Expect(!selected.has_value(),
         "no eligible host expected without observations, got " +
             DescribeSelection(selected));
  std::cout << "ok: local-node-selector-select-host-no-observations\n";
}

void TestSharedSystemMemoryBudget() {
  using naim::controller::ControllerTimeSupport;
  using naim::controller::LocalNodeSelector;
  const auto db_path = MakeTempDbPath("shared-memory");
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto fresh = ControllerTimeSupport::UtcNowSqlTimestamp();
    naim::DesiredState state;
    state.plane_name = "selector-plane";
    state.nodes = {
        MakeStoreHost("gx10-fresh", {"0"}, 0),
        MakeStoreHost("gx10-exhausted", {"0"}, 0),
        MakeStoreHost("gx10-ambiguous", {"0", "1"}, 0),
        MakeStoreHost("gx10-stale", {"0"}, 0),
    };
    for (const auto& node : state.nodes) {
      naim::RegisteredHostRecord host;
      host.node_name = node.name;
      host.registration_state = "registered";
      host.session_state = "connected";
      host.last_heartbeat_at = fresh;
      store.UpsertRegisteredHost(host);
      auto observation = MakeHostObservation(node.name, fresh, {});
      naim::GpuTelemetrySnapshot telemetry;
      telemetry.backend = "cuda";
      telemetry.source = "nvml";
      telemetry.collected_at = node.name == "gx10-stale"
          ? ControllerTimeSupport::SqlTimestampAfterSeconds(-25) : fresh;
      for (const auto& id : node.gpu_devices) {
        naim::GpuDeviceTelemetry gpu;
        gpu.gpu_device = id;
        const int available = node.name == "gx10-exhausted" ? 8192 : 65536;
        gpu.shared_system_memory = naim::GpuSharedSystemMemoryTelemetry{122880, available};
        telemetry.devices.push_back(gpu);
      }
      observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(telemetry);
      store.UpsertHostObservation(observation);
    }
    const auto inventory = LocalNodeSelector().CollectGpuInventory(store, state);
    Expect(inventory.devices.size() == 1, "The same shared pool was counted twice");
    const auto budget = inventory.devices.find({"gx10-fresh", "0"});
    Expect(budget != inventory.devices.end() && budget->second.free_mb == 49152 &&
               budget->second.total_mb == 106496,
           "Fresh shared memory did not retain the 16 GiB system reserve");
    Expect(inventory.rejections.at("gx10-exhausted/0") == "gpu_memory_budget_exhausted" &&
               inventory.rejections.at("gx10-ambiguous/0") == "gpu_memory_budget_unknown" &&
               inventory.rejections.at("gx10-stale/0") == "shared_memory_budget_stale",
           "An exhausted, ambiguous or stale memory pool became eligible");

    naim::controller::TelemetryLiveStore live;
    naim::HostTelemetryFrame frame;
    frame.node_name = "gx10-stale";
    frame.sequence = static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    frame.lane = "fast";
    frame.ttl_ms = 10000;
    frame.gpu.backend = "cuda";
    frame.gpu.source = "nvml";
    frame.gpu.collected_at = fresh;
    naim::GpuDeviceTelemetry gpu;
    gpu.gpu_device = "0";
    gpu.shared_system_memory = naim::GpuSharedSystemMemoryTelemetry{122880, 32768};
    frame.gpu.devices.push_back(gpu);
    Expect(live.Upsert(frame), "Fresh live GPU observation was not stored");
    const auto live_inventory = LocalNodeSelector(60000, &live).CollectGpuInventory(store, state);
    Expect(live_inventory.devices.at({"gx10-stale", "0"}).free_mb == 16384,
           "Fresh live memory did not replace an older inventory observation");
  }
  std::filesystem::remove(db_path);
  std::cout << "ok: local-node-selector-shared-system-memory\n";
}

int local_node_selector_tests() {
  TestAvailabilityMapping();
  TestStateBuildNormalizes();
  TestFreshnessClassification();
  TestLeastLoadedSelected();
  TestNeverSelectsDraining();
  TestNeverSelectsUnavailable();
  TestNeverSelectsStale();
  TestAllButOneStaleDegrades();
  TestAllStaleNoEligible();
  TestTieBreakDeterministic();
  TestReasonPayload();
  TestTelemetryStoreIntegration();
  TestSelectHostLeastLoadedFromStore();
  TestSelectHostAllStaleNoEligible();
  TestSelectHostDrainingExcluded();
  TestSelectHostCapabilityFiltering();
  TestSelectHostAllocationLedger();
  TestSelectHostNoObservations();
  TestSharedSystemMemoryBudget();
  return 0;
}
