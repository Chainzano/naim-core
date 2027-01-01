// Host and device selection through the real desired-state policy.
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
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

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
  bool budget_known = true;
  bool utilization_known = true;
};

// One host's telemetry observation. heartbeat_at controls freshness:
// a heartbeat older than the 60 s freshness window makes the host stale.
naim::HostObservation MakeHostObservation(
    const std::string& host_name, const std::string& heartbeat_at,
    const std::vector<std::pair<std::string, HostGpuSpec>>& gpus,
    const std::string& backend = "cuda") {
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
    device_telemetry.total_vram_available = spec.total_vram_mb > 0;
    device_telemetry.used_vram_available = spec.budget_known;
    device_telemetry.free_vram_available = spec.budget_known;
    device_telemetry.utilization_available = spec.utilization_known;
    telemetry.devices.push_back(device_telemetry);
  }
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(telemetry);
  return observation;
}

void RegisterHost(naim::ControllerStore& store, const std::string& name,
                  const std::string& heartbeat, const std::string& session = "connected") {
  naim::RegisteredHostRecord host;
  host.node_name = name;
  host.registration_state = "registered";
  host.session_state = session;
  host.last_heartbeat_at = heartbeat;
  store.UpsertRegisteredHost(host);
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
    const auto fresh = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
    for (const auto& host : hosts) {
      RegisterHost(store, host.name, fresh);
    }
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

void TestAllHostsStaleRefusesPlacement() {
  const auto stale = naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-300);
  try {
    RunPlacement(
        "s6",
        {MakeHost("host-a", {"0"}, 16384), MakeHost("host-b", {"0"}, 16384)},
        {MakeWorker("w1")},
        [&stale](naim::ControllerStore& store) {
          store.UpsertHostObservation(MakeHostObservation(
              "host-a", stale, {{"0", {16384, 8192, 50}}}));
          store.UpsertHostObservation(MakeHostObservation(
              "host-b", stale, {{"0", {16384, 1638, 10}}}));
        });
  } catch (const naim::PlaneRequestRefused& error) {
    Expect(std::string(error.what()).find("gpu_telemetry_missing_or_stale") != std::string::npos,
           "the refusal must report stale telemetry");
    std::cout << "ok: host-placement-handoff-all-hosts-stale-refused\n";
    return;
  }
  throw std::runtime_error("fallback placed a worker using stale telemetry");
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

void TestFallbackAndPinsUseSameAdmission() {
  const auto now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto stale = naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-300);
  const auto seed = [&](naim::ControllerStore& store) {
    store.UpsertHostObservation(MakeHostObservation("small", now, {{"0", {8192, 0, 0}}}));
    store.UpsertHostObservation(MakeHostObservation("stale", stale, {{"0", {24576, 0, 0}}}));
    store.UpsertHostObservation(MakeHostObservation("draining", now, {{"0", {24576, 0, 0}}}));
    store.UpsertHostObservation(MakeHostObservation("disconnected", now, {{"0", {24576, 0, 0}}}));
    store.UpsertHostObservation(MakeHostObservation("unknown", now, {{"0", {24576, 0, 0, false}}}));
    store.UpsertHostObservation(MakeHostObservation("full", now, {{"0", {24576, 24576, 0}}}));
    RegisterHost(store, "disconnected", now, "disconnected");
    naim::NodeAvailabilityOverride availability;
    availability.node_name = "draining";
    availability.availability = naim::NodeAvailability::Draining;
    store.UpsertNodeAvailabilityOverride(availability);
  };
  const std::vector<naim::NodeInventory> hosts{
      MakeHost("small", {"0"}, 8192), MakeHost("stale", {"0"}, 24576),
      MakeHost("draining", {"0"}, 24576), MakeHost("disconnected", {"0"}, 24576),
      MakeHost("unknown", {"0"}, 24576), MakeHost("full", {"0"}, 24576)};
  for (const auto& pin : {std::string{}, std::string{"unknown"}, std::string{"draining"}}) {
    bool refused = false;
    try {
      RunPlacement("guard-" + pin, hosts, {MakeWorker("w1", pin, 1.0, 12000)}, seed);
    } catch (const naim::PlaneRequestRefused& error) {
      const std::string reason = error.what();
      Expect(reason.find("gpu_memory_budget_unknown") != std::string::npos &&
                 reason.find("gpu_memory_budget_exhausted") != std::string::npos &&
                 reason.find("host_draining") != std::string::npos &&
                 reason.find("host_not_connected") != std::string::npos,
             "placement refusal must distinguish full, unknown, draining and disconnected");
      refused = true;
    }
    Expect(refused, "fallback or explicit node pin bypassed the admission filter");
  }
}

void TestPreservesPriorWorkerWithoutMeasurableBudget() {
  using nlohmann::json;
  naim::ControllerStore store(":memory:");
  store.Initialize();
  const auto now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  RegisterHost(store, "gx10", now);
  store.UpsertHostObservation(MakeHostObservation("gx10", now, {{"0", {0, 0, 0}}}));
  const json source{
      {"version", 2}, {"plane_name", "existing-gx10"}, {"plane_mode", "llm"},
      {"placement", {{"execution_node", "gx10"}}},
      {"model", {{"source", {{"type", "local"}, {"path", "/models/test.gguf"}}},
                 {"materialization", {{"mode", "reference"}, {"local_path", "/models/test.gguf"}}},
                 {"served_model_name", "test"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"worker", {{"gpu_device", "0"}}},
      {"resources", {{"worker", {{"memory_cap_mb", 12000}}}}},
  };
  auto active = naim::DesiredStateV2Renderer::Render(source);
  auto worker = std::find_if(active.instances.begin(), active.instances.end(), [](const auto& item) {
    return item.role == naim::InstanceRole::Worker;
  });
  Expect(worker != active.instances.end(), "fixture must have a worker");
  store.ReplaceDesiredState(active, 1, 0);
  store.UpdatePlaneState(active.plane_name, "running");
  store.UpdatePlaneAppliedGeneration(active.plane_name, 1);

  worker->gpu_device.reset();
  const naim::controller::DesiredStatePolicyService policy;
  policy.ResolveDesiredStateDynamicPlacements(store, &active);
  Expect(worker->node_name == "gx10" && worker->gpu_device == "0",
         "unknown NVML budget must keep an unchanged existing worker");

  worker->gpu_device.reset();
  worker->memory_cap_mb = 12500;
  bool refused = false;
  try {
    policy.ResolveDesiredStateDynamicPlacements(store, &active);
  } catch (const naim::PlaneRequestRefused&) {
    refused = true;
  }
  Expect(refused, "a higher memory cap must pass a new admission check");
}

void TestWorkerRespectsGpuReservationsAcrossPlanes() {
  naim::ControllerStore store(":memory:");
  store.Initialize();
  const auto now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  RegisterHost(store, "gx10", now);
  auto observation = MakeHostObservation("gx10", now, {{"0", {16000, 6000, 0}}});
  store.UpsertHostObservation(observation);

  using nlohmann::json;
  const json source{
      {"version", 2}, {"plane_name", "other-plane"}, {"plane_mode", "llm"},
      {"placement", {{"execution_node", "other-host"}}},
      {"model", {{"source", {{"type", "local"}, {"path", "/models/test.gguf"}}},
                 {"materialization", {{"mode", "reference"}, {"local_path", "/models/test.gguf"}}},
                 {"served_model_name", "test"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"worker", {{"gpu_device", "0"}}},
      {"apps", json::array({
          {{"name", "renderer"}, {"image", "example/renderer:dev"},
           {"placement", {{"policy", "spread"}, {"memory_mb", 6000},
                          {"backends", {"cuda"}}, {"node", "gx10"}}}},
      })},
  };
  auto other = naim::DesiredStateV2Renderer::Render(source);
  const auto find_app = [](auto& state) {
    return std::find_if(state.instances.begin(), state.instances.end(),
                        [](const auto& item) { return item.app_gpu_placement.has_value(); });
  };
  auto placed_app = find_app(other);
  Expect(placed_app != other.instances.end(), "the other plane must contain the GPU app");
  other.nodes.push_back(MakeHost("gx10", {"0"}, 16000));
  naim::DesiredStateV2Renderer::ApplyAppGpuPlacement(&other, &*placed_app, "gx10", "0", 0.6);
  auto manual_app = *placed_app;
  manual_app.app_gpu_placement.reset();
  manual_app.placement_mode = naim::PlacementMode::Manual;

  store.ReplaceDesiredState(other, 1);
  store.UpdatePlaneState(other.plane_name, "running");
  const auto stored = store.LoadDesiredState(other.plane_name);
  Expect(stored && find_app(*stored) != stored->instances.end() &&
             find_app(*stored)->gpu_device == "0",
         "the other plane must retain the placement of its GPU app");

  const naim::controller::DesiredStatePolicyService policy;
  const auto fits = [&](double fraction, int memory_mb, bool local_app = false) {
    naim::DesiredState candidate;
    candidate.plane_name = "worker-plane";
    candidate.nodes = {MakeHost("gx10", {"0"}, 16000)};
    auto worker = MakeWorker("worker", "gx10", fraction, memory_mb);
    worker.share_mode = naim::GpuShareMode::Shared;
    candidate.instances = {worker};
    if (local_app) {
      candidate.instances.push_back(manual_app);
    }
    try {
      policy.ResolveDesiredStateDynamicPlacements(store, &candidate);
    } catch (const naim::PlaneRequestRefused&) {
      return false;
    }
    return candidate.instances.front().gpu_device == "0";
  };

  Expect(!fits(0.25, 6500), "the unapplied app promise must reduce live free VRAM");
  store.UpdatePlaneAppliedGeneration(other.plane_name, 1);
  Expect(fits(0.25, 6500), "an applied promise must not also reduce live free VRAM");
  Expect(!fits(0.5, 1000), "the other plane's GPU fraction must limit the new worker");

  placed_app->app_gpu_placement->memory_mb = 8000;
  placed_app->memory_cap_mb = 8000;
  store.ReplaceDesiredState(other, 2);
  observation.plane_name = other.plane_name;
  observation.applied_generation = 1;
  observation.observed_state_json = naim::SerializeDesiredStateJson(*stored);
  store.UpsertHostObservation(observation);
  Expect(fits(0.25, 6500), "an in-flight increase must reserve only the unapplied delta");
  Expect(!fits(0.25, 7200), "the unapplied delta must limit the live headroom");

  placed_app->app_gpu_placement->memory_mb = 11000;
  placed_app->memory_cap_mb = 11000;
  store.ReplaceDesiredState(other, 3);
  store.UpdatePlaneAppliedGeneration(other.plane_name, 3);
  Expect(!fits(0.25, 6500), "applied memory promises must still limit total VRAM");

  store.UpdatePlaneState(other.plane_name, "stopped");
  Expect(fits(0.5, 6500), "a stopped plane must not reserve GPU capacity");
  Expect(!fits(0.5, 1000, true), "a manually assigned local app must reserve its GPU fraction");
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
        "second", timestamp, {{drm, {75093, 24347, 0, true, false}}}, "vulkan"));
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
  Expect(choice.labels.at("naim.placement.utilization_pct") == "unknown",
         "Vulkan without a utilization counter must show unknown");

}

void TestPreservesPriorAppWithoutMeasurableBudget() {
  using nlohmann::json;
  const std::string drm = "/dev/dri/renderD128";
  const json source{
      {"version", 2}, {"plane_name", "existing-covers"}, {"plane_mode", "llm"},
      {"placement", {{"execution_node", "gx"}, {"worker_nodes", {"ms"}}}},
      {"model", {{"source", {{"type", "local"}, {"path", "/models/test.gguf"}}},
                 {"materialization", {{"mode", "reference"}, {"local_path", "/models/test.gguf"}}},
                 {"served_model_name", "test"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"worker", {{"gpu_device", "0"}}},
      {"resources", {{"worker", {{"share_mode", "shared"}, {"gpu_fraction", 0.8},
                                 {"memory_cap_mb", 70000}}}}},
      {"apps", json::array({
          {{"name", "web"}, {"primary", true}, {"image", "example/web:dev"}},
          {{"name", "covers"}, {"image", "example/covers:dev"},
           {"placement", {{"policy", "spread"}, {"memory_mb", 4096}, {"backends", {"cuda"}}}}},
      })},
  };
  auto active = naim::DesiredStateV2Renderer::Render(source);
  naim::DesiredStateV2Renderer::ResolveAppGpuPlacements(
      &active, {{"ms", drm, "cuda", 96000, 64000}});
  for (auto& item : active.instances) {
    if (item.app_gpu_placement) {
      item.labels["naim.placement.telemetry_source"] = "nvml";
    }
  }
  naim::ControllerStore store(":memory:");
  store.Initialize();
  const auto now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  RegisterHost(store, "gx", now);
  RegisterHost(store, "ms", now);
  store.ReplaceDesiredState(active, 1);
  store.UpdatePlaneState(active.plane_name, "running");
  store.UpdatePlaneAppliedGeneration(active.plane_name, 1);
  store.UpsertHostObservation(MakeHostObservation(
      "ms", now, {{drm, {96000, 0, 0, false, false}}}));

  auto candidate = naim::DesiredStateV2Renderer::Render(source);
  const naim::controller::DesiredStatePolicyService policy;
  policy.ResolveDesiredStateDynamicPlacements(store, &candidate);
  const auto app = std::find_if(candidate.instances.begin(), candidate.instances.end(),
                                [](const auto& item) { return item.app_gpu_placement.has_value(); });
  Expect(app != candidate.instances.end() && app->node_name == "ms" && app->gpu_device == drm,
         "an unchanged app must retain its live GPU and node after losing budget telemetry");
  Expect(app->labels.at("naim.placement.telemetry_source") == "nvml",
         "the placement decision labels must survive a reload and retain the original value");
  const auto disk = std::find_if(candidate.disks.begin(), candidate.disks.end(),
                                 [&](const auto& item) { return item.name == app->private_disk_name; });
  Expect(disk != candidate.disks.end() && disk->node_name == "ms",
         "the app disk must retain its owner node");
}

}  // namespace

int host_placement_handoff_tests() {
  TestS1AllHostsFullyIdle();
  TestS2MixedUtilizationPicksFreeGpuHost();
  TestS3UserPinWinsOverSelector();
  TestS4StaleTelemetryHostSkipped();
  TestS5DrainingHostSkipped();
  TestAllHostsStaleRefusesPlacement();
  TestS7LeastLoadedHostCannotFitWorker();
  TestFallbackAndPinsUseSameAdmission();
  TestPreservesPriorWorkerWithoutMeasurableBudget();
  TestWorkerRespectsGpuReservationsAcrossPlanes();
  TestMixedBackendAppPlacement();
  TestPreservesPriorAppWithoutMeasurableBudget();
  std::cout << "host_placement_handoff_tests ok\n";
  return 0;
}
