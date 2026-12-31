// Golden placement decisions for the in-process hand-off regression (task
// 07). These expectations were captured from the legacy combined
// SelectAutoPlacement path BEFORE the INodeSelector hand-off was wired in:
// every scenario below must keep producing exactly these (host, gpu device)
// decisions after the hand-off lands. Terminology note: the legacy
// controller calls a physical machine a "node"; this suite uses "host" for
// the same machine and reserves "node" for the future controller level.
#include "naim/control/plane/desired_state_policy_service.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_time_support.h"
#include "naim/planning/planner.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/sqlite_store.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string MakeTempDbPath(const std::string& name) {
  const auto directory =
      std::filesystem::temp_directory_path() / "naim-host-placement-golden";
  std::filesystem::create_directories(directory);
  return (directory / ("golden-" + name + ".sqlite")).string();
}

struct HostGpuSpec {
  int total_vram_mb;
  int used_vram_mb;
  int utilization_pct;
};

// One host's telemetry observation. heartbeat_at controls freshness:
// a heartbeat older than the 60 s freshness window makes the host stale.
naim::HostObservation MakeHostObservation(
    const std::string& host_name, const std::string& heartbeat_at,
    const std::vector<std::pair<std::string, HostGpuSpec>>& gpus,
    const std::string& backend = "") {
  naim::HostObservation observation;
  observation.node_name = host_name;
  observation.plane_name = "golden-plane";
  observation.status = naim::HostObservationStatus::Applied;
  observation.heartbeat_at = heartbeat_at;
  naim::GpuTelemetrySnapshot telemetry;
  telemetry.source = "test";
  telemetry.backend = backend;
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
    telemetry.devices.push_back(device_telemetry);
  }
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(telemetry);
  return observation;
}

naim::NodeInventory MakeHost(const std::string& name,
                             const std::vector<std::string>& gpu_devices,
                             int memory_mb) {
  naim::NodeInventory node;
  node.name = name;
  node.platform = "linux";
  for (const auto& device : gpu_devices) {
    node.gpu_devices.push_back(device);
    node.gpu_memory_mb[device] = memory_mb;
  }
  return node;
}

naim::InstanceSpec MakeWorker(const std::string& name,
                              const std::string& pinned_host = "",
                              double gpu_fraction = 1.0,
                              std::optional<int> memory_cap_mb =
                                  std::nullopt) {
  naim::InstanceSpec worker;
  worker.name = name;
  worker.role = naim::InstanceRole::Worker;
  worker.node_name = pinned_host;
  worker.placement_mode = naim::PlacementMode::Auto;
  worker.gpu_fraction = gpu_fraction;
  worker.memory_cap_mb = memory_cap_mb;
  return worker;
}

using Decision = std::pair<std::string, std::string>;
using Decisions = std::map<std::string, Decision>;

// Runs dynamic placement over a scripted store and returns the (host, gpu
// device) decision per worker. This is the single entry point the golden
// expectations are captured from.
Decisions RunPlacement(
    const std::string& name,
    const std::vector<naim::NodeInventory>& hosts,
    const std::vector<naim::InstanceSpec>& workers,
    const std::function<void(naim::ControllerStore&)>& seed_store) {
  const auto db_path = MakeTempDbPath(name);
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (seed_store) {
      seed_store(store);
    }
    naim::DesiredState desired_state;
    desired_state.plane_name = "golden-plane";
    desired_state.nodes = hosts;
    desired_state.instances = workers;
    const naim::controller::DesiredStatePolicyService policy;
    policy.ResolveDesiredStateDynamicPlacements(store, &desired_state);
    Decisions decisions;
    for (const auto& instance : desired_state.instances) {
      if (instance.role == naim::InstanceRole::Worker) {
        decisions[instance.name] = {instance.node_name,
                                    instance.gpu_device.value_or("")};
      }
    }
    return decisions;
  } catch (...) {
    std::filesystem::remove(db_path);
    throw;
  }
}

// S1: every host is fully idle. The legacy combined scorer ties on score
// (identical telemetry) and falls back to node order; the golden decision is
// the first host. After the hand-off the selector's name tie-break must pick
// the same host because host names are aligned with node order here.
void TestS1AllHostsFullyIdle() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto decisions = RunPlacement(
      "s1",
      {MakeHost("host-a", {"0"}, 16384), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 0, 0}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 0, 0}}}));
      });
  Expect(decisions.at("w1") == Decision{"host-a", "0"},
         "S1: expected (host-a, 0), got (" + decisions.at("w1").first + ", " +
             decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s1-all-hosts-idle\n";
}

// S2: host-a has one busy (20%) and one free GPU, host-b is 70% busy. The
// legacy combined scorer prefers the free GPU on host-a (best score). The
// hand-off must route through the same host.
void TestS2MixedUtilizationPicksFreeGpuHost() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto decisions = RunPlacement(
      "s2",
      {MakeHost("host-a", {"0", "1"}, 16384), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 3276, 20}}, {"1", {16384, 0, 0}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 11468, 70}}}));
      });
  Expect(decisions.at("w1") == Decision{"host-a", "1"},
         "S2: expected (host-a, 1), got (" + decisions.at("w1").first + ", " +
             decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s2-mixed-utilization\n";
}

// S3: an explicit user pin wins. The selector must never override a user
// pin: the worker lands on the pinned host even though another host is
// completely free.
void TestS3UserPinWinsOverSelector() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto decisions = RunPlacement(
      "s3",
      {MakeHost("host-a", {"0", "1"}, 16384), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1", "host-a")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 0, 0}}, {"1", {16384, 8192, 50}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 0, 0}}}));
      });
  Expect(decisions.at("w1") == Decision{"host-a", "0"},
         "S3: expected pinned (host-a, 0), got (" + decisions.at("w1").first +
             ", " + decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s3-user-pin\n";
}

// S4: host-a is heavily loaded (80%) but its telemetry is stale (300 s).
// The legacy combined scorer already prefers host-b on score; the hand-off
// must keep the same decision (the selector excludes the stale host).
void TestS4StaleTelemetryHostSkipped() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto stale =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-300);
  const auto decisions = RunPlacement(
      "s4",
      {MakeHost("host-a", {"0"}, 16384), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1")},
      [&fresh, &stale](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", stale, {{"0", {16384, 13107, 80}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
      });
  Expect(decisions.at("w1") == Decision{"host-b", "0"},
         "S4: expected (host-b, 0), got (" + decisions.at("w1").first + ", " +
             decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s4-stale-telemetry\n";
}

// S5: host-a is draining (availability override). The legacy combined
// scorer does not read overrides, so the golden decision comes from score
// (host-b is less loaded); the hand-off must not change it (the selector
// excludes draining hosts).
void TestS5DrainingHostSkipped() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto decisions = RunPlacement(
      "s5",
      {MakeHost("host-a", {"0"}, 16384), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1")},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {16384, 14745, 90}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
        naim::NodeAvailabilityOverride override_record;
        override_record.node_name = "host-a";
        override_record.availability = naim::NodeAvailability::Draining;
        store.UpsertNodeAvailabilityOverride(override_record);
      });
  Expect(decisions.at("w1") == Decision{"host-b", "0"},
         "S5: expected (host-b, 0), got (" + decisions.at("w1").first + ", " +
             decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s5-draining-host\n";
}

// S6: every host is stale (300 s). The selector has no eligible host and the
// hand-off must fall back to the unpinned combined scorer, which still ranks
// hosts by telemetry score and picks host-b (10% vs 50%).
void TestS6AllHostsStaleFallsBackToLegacy() {
  const auto stale =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-300);
  const auto decisions = RunPlacement(
      "s6",
      {MakeHost("host-a", {"0"}, 16384), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1")},
      [&stale](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", stale, {{"0", {16384, 8192, 50}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", stale, {{"0", {16384, 1638, 10}}}));
      });
  Expect(decisions.at("w1") == Decision{"host-b", "0"},
         "S6: expected (host-b, 0), got (" + decisions.at("w1").first + ", " +
             decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s6-all-hosts-stale\n";
}

// S7: the least-loaded host (host-a, completely idle but only 8 GB GPU)
// cannot fit the worker's 12 GB memory cap; host-b (10% busy, 16 GB) can.
// The legacy combined scorer skips host-a on capacity and picks host-b; the
// hand-off must reproduce the same decision through its unpinned retry.
void TestS7LeastLoadedHostCannotFitWorker() {
  const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto decisions = RunPlacement(
      "s7",
      {MakeHost("host-a", {"0"}, 8192), MakeHost("host-b", {"0"}, 16384)},
      {MakeWorker("w1", "", 1.0, 12000)},
      [&fresh](naim::ControllerStore& store) {
        store.UpsertHostObservation(MakeHostObservation(
            "host-a", fresh, {{"0", {8192, 0, 0}}}));
        store.UpsertHostObservation(MakeHostObservation(
            "host-b", fresh, {{"0", {16384, 1638, 10}}}));
      });
  Expect(decisions.at("w1") == Decision{"host-b", "0"},
         "S7: expected (host-b, 0), got (" + decisions.at("w1").first + ", " +
             decisions.at("w1").second + ")");
  std::cout << "ok: host-placement-handoff-s7-least-loaded-host-too-small\n";
}

void TestMixedBackendAppPlacement() {
  naim::ControllerStore store(":memory:");
  store.Initialize();
  const auto now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const std::string drm = "/dev/dri/renderD128";
  naim::DesiredState state;
  state.plane_name = "golden-plane";
  state.nodes = {MakeHost("primary", {"0"}, 0), MakeHost("second", {drm}, 75093)};
  state.inference.primary_infer_node = "primary";
  state.inference.gpu_backend = "cuda";
  state.inference.gpu_backend_by_node["second"] = "vulkan";
  for (const auto& node : state.nodes) {
    naim::RegisteredHostRecord host;
    host.node_name = node.name;
    host.registration_state = "registered";
    host.session_state = "connected";
    host.last_heartbeat_at = now;
    store.UpsertRegisteredHost(host);
    auto worker = MakeWorker("worker-" + node.name, node.name, 0.8, 70000);
    worker.gpu_device = node.gpu_devices.front();
    naim::DiskSpec disk;
    disk.name = "golden-artifacts";
    disk.node_name = node.name;
    disk.kind = naim::DiskKind::PlaneShared;
    disk.container_path = "/naim/shared";
    disk.host_path = "/tmp/golden-artifacts";
    state.disks.push_back(disk);
    worker.shared_disk_name = disk.name;
    worker.share_mode = naim::GpuShareMode::Shared;
    state.instances.push_back(worker);
  }
  store.UpsertHostObservation(MakeHostObservation("primary", now, {{"0", {0, 0, 93}}}, "cuda"));
  const auto report = [&](const std::string& timestamp) {
    store.UpsertHostObservation(MakeHostObservation(
        "second", timestamp, {{drm, {75093, 24347, 0}}}, "vulkan"));
  };
  naim::InstanceSpec app;
  app.name = "covers";
  app.role = naim::InstanceRole::App;
  app.node_name = "primary";
  app.app_gpu_placement = naim::AppGpuPlacement{4096, {"cuda", "vulkan"}, std::nullopt, "primary"};
  state.instances.push_back(app);
  const naim::controller::DesiredStatePolicyService policy;
  const auto expect_refusal = [&]() {
    auto candidate = state;
    try {
      policy.ResolveDesiredStateDynamicPlacements(store, &candidate);
    } catch (const naim::PlaneRequestRefused&) {
      return;
    }
    throw std::runtime_error("spread accepted a GPU without fresh capacity");
  };
  report("2000-01-01 00:00:00");
  expect_refusal();
  report(now);
  naim::NodeAvailabilityOverride availability;
  availability.node_name = "second";
  availability.availability = naim::NodeAvailability::Draining;
  store.UpsertNodeAvailabilityOverride(availability);
  expect_refusal();
  availability.availability = naim::NodeAvailability::Active;
  store.UpsertNodeAvailabilityOverride(availability);
  state.instances.back().app_gpu_placement->memory_mb = 5094;
  expect_refusal();
  state.instances.back().app_gpu_placement->memory_mb = 4096;
  policy.ResolveDesiredStateDynamicPlacements(store, &state);
  const auto& choice = state.instances.back();
  Expect(choice.node_name == "second" && choice.gpu_device == drm &&
             state.instances.front().node_name == "primary",
         "spread must preserve the primary worker and select the second GPU");
  const auto plan = naim::FindNodeComposePlan(state, "second", {});
  Expect(plan && std::any_of(plan->services.begin(), plan->services.end(),
                             [&](const auto& service) {
    return service.name == app.name && service.gpu_backend == "vulkan" &&
           service.gpu_device == drm && !service.use_nvidia_runtime;
  }), "the app must receive the Vulkan render device");
}

}  // namespace

int host_placement_handoff_tests() {
  TestS1AllHostsFullyIdle();
  TestS2MixedUtilizationPicksFreeGpuHost();
  TestS3UserPinWinsOverSelector();
  TestS4StaleTelemetryHostSkipped();
  TestS5DrainingHostSkipped();
  TestS6AllHostsStaleFallsBackToLegacy();
  TestS7LeastLoadedHostCannotFitWorker();
  TestMixedBackendAppPlacement();
  std::cout << "host_placement_handoff_tests ok\n";
  return 0;
}
