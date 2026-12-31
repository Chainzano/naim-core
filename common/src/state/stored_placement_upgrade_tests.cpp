#include "naim/state/stored_placement_upgrade.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/control/plane/plane_realization_service.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace {

using nlohmann::json;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

json LegacyState() {
  return json{
      {"version", 2},
      {"plane_name", "upgrade-plane"},
      {"plane_mode", "llm"},
      {"model",
       {{"source",
         {{"type", "local"},
          {"path", "/models/gguf/test.gguf"},
          {"ref", "test/model"}}},
        {"materialization", {{"mode", "reference"}, {"local_path", "/models/gguf/test.gguf"}}},
        {"served_model_name", "test-model"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 2}, {"max_model_len", 4096}}},
      {"topology",
       {{"nodes",
         json::array({{{"name", "buildhost"},
                       {"execution_mode", "mixed"},
                       {"gpu_memory_mb", {{"0", 24576}, {"1", 24576}}}}})}}},
      {"infer", {{"replicas", 1}}},
      {"worker",
       {{"assignments",
         json::array({{{"node", "buildhost"}, {"gpu_device", "0"}},
                      {{"node", "buildhost"}, {"gpu_device", "1"}}})}}},
      {"app",
       {{"enabled", true},
        {"image", "example/app:dev"},
        {"volumes",
         json::array({{{"name", "private-data"},
                       {"type", "persistent"},
                       {"size_gb", 8},
                       {"mount_path", "/naim/private"},
                       {"access", "rw"}}})}}},
      {"network", {{"gateway_port", 18084}, {"inference_port", 18094}}},
  };
}

void TestSingleNodeState() {
  const json upgraded = naim::StoredPlacementUpgrade::UpgradeState(LegacyState());
  Expect(!upgraded.contains("topology"), "topology must be removed");
  Expect(upgraded.at("placement") == json{{"execution_node", "buildhost"}},
         "the topology node must become the execution node");
  Expect(upgraded.at("worker") == json{{"gpu_devices", json::array({"0", "1"})}},
         "worker assignments must become gpu_devices");
  Expect(!upgraded.at("app").contains("volumes"), "app volumes must be removed");
  Expect(upgraded.at("app").at("storage") ==
             json({{"size_gb", 8}, {"mount_path", "/naim/private"}}),
         "the app volume must become app storage");

  const auto state = naim::DesiredStateV2Renderer::Render(upgraded);
  Expect(state.placement_target == std::optional<std::string>("node:buildhost"),
         "the upgraded state must render on buildhost");
  std::cout << "ok: single-node state\n";
}

void TestWorkerNodes() {
  json legacy = LegacyState();
  legacy["topology"]["nodes"] = json::array(
      {{{"name", "head"}, {"execution_mode", "infer-only"}},
       {{"name", "gpu-a"}, {"execution_mode", "worker-only"}, {"gpu_memory_mb", {{"0", 24576}}}},
       {{"name", "gpu-b"}, {"execution_mode", "worker-only"}, {"gpu_memory_mb", {{"0", 24576}}}}});
  legacy["infer"]["node"] = "head";
  legacy["app"]["node"] = "head";
  legacy["worker"]["assignments"] = json::array(
      {{{"node", "gpu-a"}, {"gpu_device", "0"}}, {{"node", "gpu-b"}, {"gpu_device", "0"}}});
  const json upgraded = naim::StoredPlacementUpgrade::UpgradeState(legacy);
  Expect(upgraded.at("placement") ==
             json({{"execution_node", "head"},
                   {"worker_nodes", json::array({"gpu-a", "gpu-b"})}}),
         "worker assignment nodes must become placement.worker_nodes");
  Expect(upgraded.at("worker") == json{{"gpu_device", "0"}},
         "one shared GPU index must become worker.gpu_device");
  Expect(!upgraded.at("infer").contains("node") && !upgraded.at("app").contains("node"),
         "service nodes must be removed");
  std::cout << "ok: worker nodes\n";
}

void TestAppsAndPrimaryNode() {
  json legacy = LegacyState();
  legacy.erase("topology");
  legacy.erase("app");
  legacy["placement"] = {{"primary_node", "buildhost"}};
  legacy["worker"] = {{"gpu_device", "0"}};
  legacy["apps"] = json::array(
      {{{"name", "chat"},
        {"volumes",
         json::array({{{"type", "persistent"}, {"size_gb", 4}, {"mount_path", "/data"}}})}}});
  const json upgraded = naim::StoredPlacementUpgrade::UpgradeState(legacy);
  Expect(upgraded.at("placement") == json{{"execution_node", "buildhost"}},
         "placement.primary_node must become placement.execution_node");
  Expect(upgraded.at("apps").at(0) ==
             json({{"name", "chat"}, {"storage", {{"size_gb", 4}, {"mount_path", "/data"}}}}),
         "apps[].volumes must become apps[].storage");
  auto with_gpu_placement = legacy;
  const json gpu_placement{{"policy", "spread"}, {"memory_mb", 4096},
                           {"backends", {"vulkan", "cuda"}}, {"node", "buildhost"}};
  with_gpu_placement["apps"][0]["node"] = "buildhost";
  with_gpu_placement["apps"][0]["placement"] = gpu_placement;
  const auto upgraded_gpu = naim::StoredPlacementUpgrade::UpgradeState(with_gpu_placement);
  Expect(!upgraded_gpu.at("apps").at(0).contains("node") &&
             upgraded_gpu.at("apps").at(0).at("placement") == gpu_placement,
         "the upgrade must remove the old node field and keep the GPU placement request");
  std::cout << "ok: apps and primary node\n";
}

void TestCurrentStateStaysUnchanged() {
  json current = LegacyState();
  current.erase("topology");
  current["placement"] = {{"execution_node", "buildhost"}};
  current["worker"] = {{"gpu_devices", json::array({"0", "1"})}};
  current["app"].erase("volumes");
  current["app"]["storage"] = {{"size_gb", 8}, {"mount_path", "/naim/private"}};
  Expect(naim::StoredPlacementUpgrade::UpgradeState(current) == current,
         "a current state must stay unchanged");
  const json version_one = {{"version", 1}, {"topology", json::object()}};
  Expect(naim::StoredPlacementUpgrade::UpgradeState(version_one) == version_one,
         "a state that is not v2 must stay unchanged");
  std::cout << "ok: current state unchanged\n";
}

void TestServiceOnOtherNodeIsRejected() {
  json legacy = LegacyState();
  legacy["infer"]["node"] = "buildhost";
  legacy["app"]["node"] = "other";
  bool rejected = false;
  try {
    (void)naim::StoredPlacementUpgrade::UpgradeState(legacy);
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  Expect(rejected, "a service on another node must not move without a message");
  std::cout << "ok: service on other node rejected\n";
}

std::string LoadStoredJson(const std::filesystem::path& db_path, const std::string& plane) {
  sqlite3* db = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "open test database");
  sqlite3_stmt* statement = nullptr;
  sqlite3_prepare_v2(db, "SELECT desired_state_json FROM planes WHERE name = ?1;", -1,
                     &statement, nullptr);
  sqlite3_bind_text(statement, 1, plane.c_str(), -1, SQLITE_TRANSIENT);
  std::string text;
  if (sqlite3_step(statement) == SQLITE_ROW) {
    text = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
  }
  sqlite3_finalize(statement);
  sqlite3_close(db);
  return text;
}

void InsertPlane(const std::filesystem::path& db_path, const std::string& plane,
                 const std::string& desired_state_json) {
  sqlite3* db = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "open test database");
  sqlite3_stmt* statement = nullptr;
  sqlite3_prepare_v2(db,
                     "INSERT INTO planes(name, shared_disk_name, desired_state_json, state) "
                     "VALUES(?1, ?1, ?2, 'stopped');",
                     -1, &statement, nullptr);
  sqlite3_bind_text(statement, 1, plane.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 2, desired_state_json.c_str(), -1, SQLITE_TRANSIENT);
  const int result = sqlite3_step(statement);
  sqlite3_finalize(statement);
  sqlite3_close(db);
  Expect(result == SQLITE_DONE, "insert test plane");
}

void TestStoredRecords() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto db_path = std::filesystem::temp_directory_path() /
                       ("naim-placement-upgrade-tests-" + std::to_string(suffix) + ".sqlite");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
  }
  json bad = LegacyState();
  bad["app"]["node"] = "other";
  InsertPlane(db_path, "legacy", LegacyState().dump());
  InsertPlane(db_path, "bad", bad.dump());
  InsertPlane(db_path, "empty", "");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    Expect(store.UpgradeStoredPlacement() == 1, "one record must change");
    Expect(store.UpgradeStoredPlacement() == 0, "a second run must change nothing");
  }
  {
    naim::ControllerStore store(db_path.string());
    naim::RegisteredHostRecord host;
    host.node_name = "n1";
    host.derived_role = "worker";
    store.UpsertRegisteredHost(host);
    Expect(store.UpgradeStoredNodeRoles() == 1 && store.UpgradeStoredNodeRoles() == 0,
           "one role must change, and only one time");
    Expect(store.LoadRegisteredHost("n1")->derived_role == "compute",
           "the stored role must have its new name");
  }
  const json stored = json::parse(LoadStoredJson(db_path, "legacy"));
  Expect(stored.at("placement") == json{{"execution_node", "buildhost"}},
         "the stored record must have the execution node");
  Expect(json::parse(LoadStoredJson(db_path, "bad")) == bad,
         "a record that cannot change must stay as it is");
  Expect(LoadStoredJson(db_path, "empty").empty(), "an empty record must stay empty");
  std::filesystem::remove(db_path);
  std::cout << "ok: stored records\n";
}

void TestPlaneDiskStorageNamespaces() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto db_path = std::filesystem::temp_directory_path() /
                       ("naim-plane-disk-namespace-tests-" + std::to_string(suffix) + ".sqlite");
  auto fixture = naim::StoredPlacementUpgrade::UpgradeState(LegacyState());
  auto state = naim::DesiredStateV2Renderer::Render(fixture);
  Expect(state.disks.size() > 1, "the fixture needs a shared disk and private disks");
  const std::string supplied_namespace(32, 'f');
  for (auto& disk : state.disks) {
    disk.storage_namespace = supplied_namespace;
  }
  const auto disks_have_namespace = [](const naim::DesiredState& desired,
                                        const std::string& expected) {
    return !desired.disks.empty() &&
           std::ranges::all_of(desired.disks, [&](const naim::DiskSpec& disk) {
             return disk.storage_namespace == expected;
           });
  };

  std::string first_namespace;
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    store.ReplaceDesiredState(state, 1);
    const auto persisted = store.LoadDesiredState(state.plane_name);
    Expect(persisted.has_value() && persisted->disks.size() == state.disks.size(),
           "a new plane must reload all disks");
    first_namespace = persisted->disks.front().storage_namespace;
    Expect(first_namespace.size() == 32 &&
               first_namespace.find_first_not_of("0123456789abcdef") == std::string::npos &&
               first_namespace != supplied_namespace,
           "the controller must assign a new 32-digit lowercase hexadecimal namespace");
    Expect(disks_have_namespace(*persisted, first_namespace),
           "all disks in a plane must use the assigned namespace");
    const auto projected = naim::SerializeDesiredStateV2Json(*persisted);
    Expect(projected.find("storage_namespace") == std::string::npos &&
               projected.find(first_namespace) == std::string::npos &&
               LoadStoredJson(db_path, state.plane_name).find("storage_namespace") ==
                   std::string::npos,
           "v2 state must omit the internal disk namespace");
    const auto slice = naim::SliceDesiredStateForNode(*persisted, "buildhost");
    const auto round_trip = naim::DeserializeDesiredStateJson(naim::SerializeDesiredStateJson(slice));
    Expect(disks_have_namespace(slice, first_namespace) &&
               disks_have_namespace(round_trip, first_namespace),
           "node slices and expanded assignment round trips must carry the disk namespace");

    const naim::ComposeSettings compose;
    const naim::controller::ControllerRuntimeSupportService runtime;
    const naim::controller::PlaneRealizationService realization(&runtime, 30, compose);
    const auto stop = realization.BuildStopPlaneAssignments(*persisted, 1, "", {});
    const auto restart = realization.BuildHostAssignments(*persisted, "", 1, {}, {}, std::nullopt);
    Expect(stop.size() == 1 && restart.size() == 1 &&
               disks_have_namespace(naim::DeserializeDesiredStateJson(stop.front().desired_state_json),
                                    first_namespace) &&
               disks_have_namespace(naim::DeserializeDesiredStateJson(restart.front().desired_state_json),
                                    first_namespace),
           "stop and subsequent start must use the same namespace in their assignments");

    store.ReplaceDesiredState(state, 2);
    Expect(store.LoadDesiredGeneration(state.plane_name) == 2 &&
               disks_have_namespace(store.LoadDesiredState(state.plane_name).value(), first_namespace),
           "replacing configuration must keep the existing namespace and ignore the supplied value");
  }
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    Expect(disks_have_namespace(store.LoadDesiredState(state.plane_name).value(), first_namespace),
           "the namespace must survive a controller store restart");
    // Exercise the normalized table fallback on this single-plane test database.
    sqlite3* db = nullptr;
    Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "open the fallback fixture");
    const int cleared = sqlite3_exec(db, "UPDATE planes SET desired_state_json = '';",
                                     nullptr, nullptr, nullptr);
    sqlite3_close(db);
    Expect(cleared == SQLITE_OK &&
               disks_have_namespace(store.LoadDesiredState(state.plane_name).value(), first_namespace),
           "normalized disk records must use the same namespace as the JSON representation");
    store.DeletePlane(state.plane_name);
    Expect(!store.LoadDesiredState(state.plane_name), "the plane row must be gone before recreation");
    store.ReplaceDesiredState(state, 1);
    const auto recreated = store.LoadDesiredState(state.plane_name).value();
    const auto new_namespace = recreated.disks.front().storage_namespace;
    Expect(new_namespace.size() == 32 && new_namespace != first_namespace &&
               new_namespace != supplied_namespace && disks_have_namespace(recreated, new_namespace),
           "recreating the same plane name must assign a different namespace");
  }
  // An old row has an empty namespace even if its expanded payload supplies one.
  fixture["plane_name"] = "legacy-disk-namespace";
  auto legacy = naim::DesiredStateV2Renderer::Render(fixture);
  for (auto& disk : legacy.disks) {
    disk.storage_namespace = supplied_namespace;
  }
  InsertPlane(db_path, legacy.plane_name, naim::SerializeDesiredStateJson(legacy));
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    Expect(disks_have_namespace(store.LoadDesiredState(legacy.plane_name).value(), ""),
           "a legacy plane must use the default empty namespace from its row");
    store.ReplaceDesiredState(legacy, 2);
    Expect(disks_have_namespace(store.LoadDesiredState(legacy.plane_name).value(), ""),
           "replacing legacy state must not move existing disks to a new namespace");
  }
  std::filesystem::remove(db_path);
  std::cout << "ok: plane disk namespaces\n";
}

}  // namespace

int stored_placement_upgrade_tests() {
  TestSingleNodeState();
  TestWorkerNodes();
  TestAppsAndPrimaryNode();
  TestCurrentStateStaysUnchanged();
  TestServiceOnOtherNodeIsRejected();
  TestStoredRecords();
  TestPlaneDiskStorageNamespaces();
  return 0;
}
