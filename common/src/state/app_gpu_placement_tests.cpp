#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace {

using naim::AppGpuPlacementDevice;
using naim::DesiredStateV2Renderer;

void Expect(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DesiredState BuildState() {
  naim::DesiredState state;
  state.plane_name = "spread";
  state.inference.primary_infer_node = "gx";
  state.inference.gpu_backend = "cuda";
  state.inference.gpu_backend_by_node["ms"] = "vulkan";
  for (const char* name : {"gx", "ms"}) {
    naim::NodeInventory node;
    node.name = name;
    node.execution_mode = naim::HostExecutionMode::Mixed;
    state.nodes.push_back(node);
  }

  naim::InstanceSpec worker;
  worker.name = "worker";
  worker.role = naim::InstanceRole::Worker;
  worker.node_name = "ms";
  worker.gpu_device = "0";
  worker.share_mode = naim::GpuShareMode::Shared;
  worker.gpu_fraction = 0.8;
  worker.memory_cap_mb = 70000;
  state.instances.push_back(worker);

  naim::InstanceSpec app;
  app.name = "app-gpu";
  app.plane_name = state.plane_name;
  app.role = naim::InstanceRole::App;
  app.node_name = "gx";
  app.private_disk_name = "app-gpu-private";
  app.app_gpu_placement = naim::AppGpuPlacement{4096, {"cuda", "vulkan"}, std::nullopt, "gx"};
  state.instances.push_back(app);

  naim::DiskSpec disk;
  disk.name = app.private_disk_name;
  disk.kind = naim::DiskKind::AppPrivate;
  disk.plane_name = state.plane_name;
  disk.owner_name = app.name;
  disk.node_name = app.node_name;
  state.disks.push_back(disk);
  return state;
}

const std::vector<AppGpuPlacementDevice> kInventory = {
    {"gx", "0", "cuda", 96000, 80000},
    {"ms", "0", "vulkan", 75093, 5000},
    {"outside", "0", "cuda", 96000, 96000},
};

void ExpectRefusal(naim::DesiredState* state,
                   const std::vector<AppGpuPlacementDevice>& inventory) {
  try {
    DesiredStateV2Renderer::ResolveAppGpuPlacements(state, inventory);
  } catch (const naim::PlaneRequestRefused&) {
    return;
  }
  throw std::runtime_error("Expected app GPU allocation to be refused");
}

void TestStoredAppGpuPlacement() {
  using nlohmann::json;
  const json source{
      {"version", 2},
      {"plane_name", "spread-stored"},
      {"plane_mode", "llm"},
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
          {{"name", "gpu"}, {"image", "example/gpu:dev"},
           {"placement", {{"policy", "spread"}, {"memory_mb", 4096}, {"backends", {"cuda"}}}}},
      })},
  };
  auto state = DesiredStateV2Renderer::Render(source);
  auto inventory = kInventory;
  inventory[1].backend = "cuda";
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&state, inventory);

  naim::ControllerStore store(":memory:");
  store.Initialize();
  store.ReplaceDesiredState(state, 1);
  auto restored = store.LoadDesiredState(state.plane_name);
  Expect(restored.has_value(), "Expected the plane to reload from the controller store");
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&*restored, {});
  const auto app = std::find_if(
      restored->instances.begin(), restored->instances.end(),
      [](const naim::InstanceSpec& instance) { return instance.app_gpu_placement.has_value(); });
  Expect(app != restored->instances.end() && app->node_name == "ms" && app->gpu_device == "0" &&
             app->memory_cap_mb == 4096 && app->gpu_fraction > 0.0 &&
             app->app_gpu_placement->fallback_node == "gx",
         "Expected SQL reload to restore the admitted app placement without telemetry");
  const auto disk = std::find_if(
      restored->disks.begin(), restored->disks.end(),
      [&](const naim::DiskSpec& item) { return item.name == app->private_disk_name; });
  Expect(disk != restored->disks.end() && disk->node_name == "ms",
         "Expected SQL reload to restore the selected app disk node");
}

}  // namespace

int app_gpu_placement_tests() {
  auto state = BuildState();
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&state, kInventory);
  const auto& app = state.instances[1];
  Expect(app.node_name == "ms", "Expected the fitting non-primary GPU to win");
  Expect(app.gpu_device == "0" && app.memory_cap_mb == 4096 &&
             app.share_mode == naim::GpuShareMode::Shared &&
             std::abs(app.gpu_fraction - 4096.0 / 75093) < 1e-9 &&
             app.environment.at("NAIM_GPU_BACKEND") == "vulkan",
         "Expected GPU device, share, memory cap and backend");
  Expect(state.disks.front().node_name == "ms", "Expected app disk on the selected node");
  const auto restored = naim::DeserializeDesiredStateJson(naim::SerializeDesiredStateJson(state));
  Expect(restored.instances[1].app_gpu_placement->memory_mb == 4096 &&
             restored.instances[1].app_gpu_placement->fallback_node == "gx" &&
             restored.instances[1].node_name == "ms",
         "Expected the runtime JSON to retain intent and the selected node");
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&state, {});
  Expect(app.node_name == "ms", "Expected a resolved app to retain its node");

  auto backend = BuildState();
  backend.instances[1].app_gpu_placement->backends = {"cuda"};
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&backend, kInventory);
  Expect(backend.instances[1].node_name == "gx", "Expected the compatible backend");

  auto fractional = BuildState();
  fractional.instances.front().gpu_fraction = 0.96;
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&fractional, kInventory);
  Expect(fractional.instances[1].node_name == "gx", "Expected fallback when GPU fraction is full");

  auto held = BuildState();
  auto constrained_inventory = kInventory;
  constrained_inventory[1].allocated_fraction = 0.04;
  constrained_inventory[1].allocated_memory_mb = 1000;
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&held, constrained_inventory);
  Expect(held.instances[1].node_name == "gx", "Expected existing reservations to reduce headroom");

  auto pinned = BuildState();
  auto second = pinned.instances[1];
  second.name = "app-pinned";
  second.app_gpu_placement->node = "ms";
  pinned.instances.push_back(second);
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&pinned, kInventory);
  Expect(pinned.instances[1].node_name == "gx" && pinned.instances[2].node_name == "ms",
         "Expected to reserve the pinned app first and account for its share");

  auto atomic = BuildState();
  auto impossible = atomic.instances[1];
  impossible.name = "app-impossible";
  impossible.app_gpu_placement->memory_mb = 100000;
  atomic.instances.push_back(impossible);
  ExpectRefusal(&atomic, kInventory);
  Expect(!atomic.instances[1].gpu_device.has_value() && atomic.disks[0].node_name == "gx",
         "Expected refusal to leave the app and its disk unchanged");

  auto outside = BuildState();
  outside.instances[1].app_gpu_placement->node = "outside";
  ExpectRefusal(&outside, kInventory);

  auto no_probe = BuildState();
  no_probe.instances[1].app_gpu_placement->node = "ms";
  constrained_inventory[1].free_memory_mb = -1;
  ExpectRefusal(&no_probe, constrained_inventory);

  auto exclusive = BuildState();
  exclusive.instances[1].app_gpu_placement->node = "ms";
  exclusive.instances.front().share_mode = naim::GpuShareMode::Exclusive;
  ExpectRefusal(&exclusive, kInventory);

  auto legacy = BuildState();
  legacy.instances[1].app_gpu_placement.reset();
  DesiredStateV2Renderer::ResolveAppGpuPlacements(&legacy, {});
  Expect(legacy.instances[1].node_name == "gx" && !legacy.instances[1].gpu_device.has_value(),
         "Expected existing apps to retain ordinary placement");
  TestStoredAppGpuPlacement();
  return 0;
}
