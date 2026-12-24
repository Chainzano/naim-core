#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "naim/core/platform_compat.h"
#include "naim/planning/network_snapshot.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"
#include "naim/control/planning/gossip_network_snapshot_source.h"
#include "naim/control/planning/gossip_service.h"
#include "naim/control/planning/network_leader_state.h"
#include "naim/control/planning/network_snapshot_store.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::int64_t CurrentUnixMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// SQL (UTC) timestamp N seconds in the past: the store heartbeat format.
std::string SqlTimestampAgo(long long seconds) {
  const std::time_t stamp = std::time(nullptr) - seconds;
  std::tm tm{};
  if (!naim::platform::GmTime(&stamp, &tm)) {
    throw std::runtime_error("failed to format the test timestamp");
  }
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
  return out.str();
}

std::string MakeTempDbPath(const std::string& name) {
  const auto directory =
      std::filesystem::temp_directory_path() / "naim-network-snapshot-tests";
  std::filesystem::create_directories(directory);
  return (directory / ("snapshot-" + name + ".sqlite")).string();
}

naim::CpuTelemetrySnapshot MakeCpu(std::uint64_t total_bytes,
                                   std::uint64_t available_bytes) {
  naim::CpuTelemetrySnapshot cpu;
  cpu.total_memory_bytes = total_bytes;
  cpu.available_memory_bytes = available_bytes;
  return cpu;
}

naim::GpuTelemetrySnapshot MakeGpu(
    const std::vector<std::pair<int, int>>& devices) {  // (total_mb, used_mb)
  naim::GpuTelemetrySnapshot gpu;
  int index = 0;
  for (const auto& [total_mb, used_mb] : devices) {
    naim::GpuDeviceTelemetry device;
    device.gpu_device = std::to_string(index++);
    device.total_vram_mb = total_mb;
    device.used_vram_mb = used_mb;
    gpu.devices.push_back(std::move(device));
  }
  return gpu;
}

naim::DiskTelemetrySnapshot MakeDisk(
    const std::vector<std::pair<std::uint64_t, std::uint64_t>>& items) {
  naim::DiskTelemetrySnapshot disk;
  int index = 0;
  for (const auto& [total_bytes, used_bytes] : items) {
    naim::DiskTelemetryRecord item;
    item.disk_name = "disk" + std::to_string(index++);
    item.total_bytes = total_bytes;
    item.used_bytes = used_bytes;
    disk.items.push_back(std::move(item));
  }
  return disk;
}

// UpsertHostObservation stamps heartbeat_at = CURRENT_TIMESTAMP, so the
// heartbeat is rewritten afterwards to control the age deterministically.
void RewindHeartbeat(const std::string& db_path, const std::string& node_name,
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

void SeedHostObservation(
    const std::string& db_path, naim::ControllerStore& store,
    const std::string& node_name, const naim::CpuTelemetrySnapshot& cpu,
    const naim::GpuTelemetrySnapshot& gpu,
    const naim::DiskTelemetrySnapshot& disk, long long heartbeat_ago_seconds) {
  naim::HostObservation observation;
  observation.node_name = node_name;
  observation.plane_name = "snapshot-plane";
  observation.status = naim::HostObservationStatus::Applied;
  observation.cpu_telemetry_json = naim::SerializeCpuTelemetryJson(cpu);
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
  observation.disk_telemetry_json = naim::SerializeDiskTelemetryJson(disk);
  store.UpsertHostObservation(observation);
  RewindHeartbeat(db_path, node_name, SqlTimestampAgo(heartbeat_ago_seconds));
}

naim::NodeState MakeState(
    const std::string& name, double cpu, double gpu, double disk,
    bool stale = false,
    naim::NodeSelectionAvailability availability =
        naim::NodeSelectionAvailability::kAvailable,
    const std::string& controller_name = "") {
  naim::NodeState state;
  state.load.node_name = name;
  state.load.cpu = cpu;
  state.load.gpu = gpu;
  state.load.disk = disk;
  state.load.min = std::min({cpu, gpu, disk});
  state.load.max = std::max({cpu, gpu, disk});
  state.load.observed_at_ms = 1000;
  state.load.stale = stale;
  state.availability = availability;
  state.controller_name = controller_name;
  return state;
}

void TestStoreAdapter() {
  const auto db_path = MakeTempDbPath("store-adapter");
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::controller::ControllerNetworkSnapshotStore adapter(store);
  Expect(!adapter.LoadLatest().has_value(), "empty store -> nullopt");

  naim::NetworkSnapshot first;
  first.captured_at_ms = 1000;
  first.controller_name = "ctrl-1";
  first.nodes["n1"] = MakeState("n1", 0.1, 0.2, 0.3, true,
                                naim::NodeSelectionAvailability::kOverloaded,
                                "ctrl-1");
  Expect(adapter.Save(first), "first save accepted");
  auto loaded = adapter.LoadLatest();
  Expect(loaded.has_value() && *loaded == first,
         "the stored capture round-trips");

  naim::NetworkSnapshot second;
  second.captured_at_ms = 2000;
  second.controller_name = "ctrl-1";
  second.nodes["n1"] = MakeState("n1", 0.5, 0.5, 0.5, false,
                                 naim::NodeSelectionAvailability::kAvailable,
                                 "ctrl-1");
  Expect(adapter.Save(second), "second save accepted (append-only)");
  loaded = adapter.LoadLatest();
  Expect(loaded.has_value() && loaded->captured_at_ms == 2000,
         "the freshest capture is the latest");

  naim::NetworkSnapshot unstamped = second;
  unstamped.captured_at_ms = 0;
  Expect(!adapter.Save(unstamped), "an unstamped view is rejected");
  naim::NetworkSnapshot unowned = second;
  unowned.controller_name = "";
  Expect(!adapter.Save(unowned), "an unowned view is rejected");
  loaded = adapter.LoadLatest();
  Expect(loaded.has_value() && loaded->captured_at_ms == 2000,
         "rejections did not disturb the latest");
  std::filesystem::remove(db_path);
  std::cout << "ok: controller-network-snapshot-store-adapter\n";
}

void TestSaveLatestOnly() {
  const auto db_path = MakeTempDbPath("save-latest-only");
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::NetworkSnapshot first;
  first.captured_at_ms = 1000;
  first.controller_name = "ctrl-1";
  first.nodes["n1"] = MakeState("n1", 0.1, 0.2, 0.3, false,
                                naim::NodeSelectionAvailability::kAvailable,
                                "ctrl-1");
  naim::NetworkSnapshot second;
  second.captured_at_ms = 2000;
  second.controller_name = "ctrl-1";
  second.nodes["n1"] = MakeState("n1", 0.5, 0.5, 0.5, false,
                                 naim::NodeSelectionAvailability::kAvailable,
                                 "ctrl-1");

  store.SaveLatestNetworkSnapshot(first);
  store.SaveLatestNetworkSnapshot(second);

  const auto latest = store.LoadLatestNetworkSnapshot();
  Expect(latest.has_value() && *latest == second,
         "SaveLatestNetworkSnapshot keeps the newest capture");

  {
    sqlite3* db = nullptr;
    Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK,
           "failed to open db for row-count check");
    sqlite3_stmt* stmt = nullptr;
    Expect(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM network_snapshots;",
                              -1, &stmt, nullptr) == SQLITE_OK,
           "failed to prepare the row count");
    int rows = -1;
    if (stmt != nullptr && sqlite3_step(stmt) == SQLITE_ROW) {
      rows = sqlite3_column_int(stmt, 0);
    }
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    Expect(rows == 1, "only the latest snapshot is retained (no history)");
  }

  std::filesystem::remove(db_path);
  std::cout << "ok: controller-network-snapshot-save-latest-only\n";
}

void TestCaptureEndToEnd() {
  const auto db_path = MakeTempDbPath("capture-e2e");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHostObservation(db_path, store, "host-a", MakeCpu(1000, 900),
                      MakeGpu({{1000, 100}}), MakeDisk({{1000, 100}}), 0);
  naim::controller::GossipService gossip("ctrl-1", "url-ctrl-1",
                                         /*transport*/ {}, /*self_load*/ {},
                                         1000, 3);
  naim::controller::GossipNetworkSnapshotSource source(store, "ctrl-1", gossip);
  naim::controller::ControllerNetworkSnapshotStore adapter(store);

  const auto now_ms = CurrentUnixMillis();
  const auto captured =
      naim::CaptureNetworkSnapshot(source, adapter, "ctrl-1", now_ms);
  Expect(captured.captured_at_ms == now_ms, "the capture is stamped");
  Expect(captured.controller_name == "ctrl-1", "the capture is owned");
  Expect(captured.nodes.size() == 1,
         "self is captured (no gossip peers in an empty seed)");
  const auto latest = adapter.LoadLatest();
  Expect(latest.has_value() && *latest == captured,
         "the captured view is persisted and loadable");

  std::filesystem::remove(db_path);
  std::cout << "ok: controller-network-snapshot-capture-end-to-end\n";
}

// A leader-less election clears the persisted leader: a restart must not
// resurrect a stale name.
void TestLeaderClearedWhenNoCandidate() {
  const auto db_path = MakeTempDbPath("leader-clear");
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::controller::NetworkLeaderState leader("ctl-a");
  store.UpsertControllerSetting(naim::controller::kNetworkLeaderSettingKey,
                                "ctl-b");
  leader.Load(store);
  Expect(leader.CurrentLeader().has_value() &&
             *leader.CurrentLeader() == "ctl-b",
         "the persisted leader loads");
  const naim::NetworkSnapshot empty;  // no nodes: nobody is eligible
  const auto result = leader.Reconcile(store, empty);
  Expect(!result.leader.has_value(), "an empty snapshot elects nobody");
  Expect(!leader.CurrentLeader().has_value(),
         "the in-memory leader is cleared");
  naim::controller::NetworkLeaderState reloaded("ctl-a");
  reloaded.Load(store);
  Expect(!reloaded.CurrentLeader().has_value(),
         "a restart does not resurrect the stale leader");
  std::filesystem::remove(db_path);
  std::cout << "ok: network-leader-cleared-when-no-candidate\n";
}

// The validated peer-load registry feeds the snapshot source: a fresh report
// wins over a peer's stale gossiped placeholder.
void TestSourcePrefersValidatedPeerReport() {
  const auto db_path = MakeTempDbPath("source-registry");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHostObservation(db_path, store, "host-a", MakeCpu(1000, 900),
                      MakeGpu({{1000, 100}}), MakeDisk({{1000, 100}}), 0);
  const auto seed = naim::ParseGossipSeed("peer-a=http://peer-a");
  naim::controller::GossipService gossip("ctrl-1", "url-ctrl-1",
                                         /*transport*/ {}, /*self_load*/ {},
                                         1000, 3, seed);
  const auto now_ms = CurrentUnixMillis();
  naim::NodeLoadRegistry registry;
  naim::NodeLoadSnapshot report;
  report.node_name = "peer-a";
  report.cpu = 0.25;
  report.observed_at_ms = now_ms - 1000;
  Expect(registry.Update("peer-a", report), "the report is recorded");
  naim::controller::GossipNetworkSnapshotSource source(
      store, "ctrl-1", gossip, naim::NodeSelectionPolicyConfig{}, &registry);
  const auto states = source.CurrentNodeStates(now_ms);
  const auto peer = std::find_if(states.begin(), states.end(),
                                 [](const naim::NodeState& state) {
                                   return state.controller_name == "peer-a";
                                 });
  Expect(peer != states.end(), "the seeded peer is in the snapshot");
  Expect(peer->load.cpu == 0.25,
         "the validated report replaces the stale placeholder");
  Expect(!peer->load.stale &&
             peer->availability == naim::NodeSelectionAvailability::kAvailable,
         "the validated report re-derives availability");
  // Without the registry the placeholder stays unknown/stale.
  naim::controller::GossipNetworkSnapshotSource bare(store, "ctrl-1", gossip);
  const auto bare_states = bare.CurrentNodeStates(now_ms);
  const auto bare_peer = std::find_if(bare_states.begin(), bare_states.end(),
                                      [](const naim::NodeState& state) {
                                        return state.controller_name == "peer-a";
                                      });
  Expect(bare_peer != bare_states.end() && bare_peer->load.stale &&
             bare_peer->availability == naim::NodeSelectionAvailability::kUnknown,
         "without the registry the placeholder stays unknown");
  std::filesystem::remove(db_path);
  std::cout << "ok: source-prefers-validated-peer-report\n";
}

}  // namespace

int controller_network_snapshot_store_tests() {
  TestStoreAdapter();
  TestSaveLatestOnly();
  TestCaptureEndToEnd();
  TestLeaderClearedWhenNoCandidate();
  TestSourcePrefersValidatedPeerReport();
  return 0;
}
