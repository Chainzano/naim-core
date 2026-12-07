#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/controller_time_support.h"
#include "campus/campus_plane_status_policy.h"
#include "campus/campus_revision_log.h"
#include "campus/campus_service.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("campus_service_tests: " + message);
  }
}

std::string MakeTempDbPath(const std::string& test_name) {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root =
      fs::temp_directory_path() / ("naim-campus-tests-" + std::to_string(suffix)) / test_name;
  std::error_code error;
  fs::remove_all(root, error);
  fs::create_directories(root);
  return (root / "controller.sqlite").string();
}

void TestStatusPolicy() {
  const naim::controller::CampusPlaneStatusPolicy policy;
  naim::controller::CampusPlaneFacts facts;
  facts.state = "running";
  facts.generation = 3;
  facts.applied_generation = 3;
  Expect(policy.Evaluate(facts).status == "ok", "a healthy plane is not ok");

  facts.hot_nodes = {"n1"};
  auto status = policy.Evaluate(facts);
  Expect(status.status == "slow" && status.reasons == std::vector<std::string>{"hot_node:n1"},
         "a hot node does not make the plane slow");

  facts.starting_instances = {"worker-a"};
  Expect(policy.Evaluate(facts).status == "starting", "starting is not above slow");

  facts.applied_generation = 2;
  status = policy.Evaluate(facts);
  Expect(status.status == "updating" &&
             status.reasons == std::vector<std::string>{"generation:2/3"},
         "an old applied generation does not give updating");

  facts.failed_instances = {"infer-a"};
  facts.offline_nodes = {"n2"};
  status = policy.Evaluate(facts);
  Expect(status.status == "alarm" &&
             status.reasons ==
                 std::vector<std::string>{"node_offline:n2", "instance_failed:infer-a"},
         "failures do not give alarm with all causes");

  facts.state = "stopped";
  status = policy.Evaluate(facts);
  Expect(status.status == "stopped" && status.reasons.empty(),
         "the plane state does not come first");

  Expect(policy.IsFailedPhase("failed") && policy.IsFailedPhase("error") &&
             !policy.IsFailedPhase("starting"),
         "failed phases are not detected");
  std::cout << "ok: campus-status-policy\n";
}

std::vector<naim::controller::CampusEntry> Entries(int alpha, bool with_beta) {
  std::vector<naim::controller::CampusEntry> entries{{"plane", "alpha", json{{"v", alpha}}}};
  if (with_beta) {
    entries.push_back({"plane", "beta", json{{"v", 1}}});
  }
  return entries;
}

void TestRevisionLog() {
  naim::controller::CampusRevisionLog log;
  auto changes = log.Update(Entries(1, true), std::nullopt);
  Expect(changes.full && changes.revision == 1 && changes.changed.size() == 2,
         "the first answer is not full");

  changes = log.Update(Entries(1, true), 1);
  Expect(!changes.full && changes.revision == 1 && changes.changed.empty() &&
             changes.removed.empty(),
         "an unchanged snapshot gave changes");

  changes = log.Update(Entries(2, true), 1);
  Expect(!changes.full && changes.revision == 2 && changes.changed == std::vector<std::size_t>{0},
         "only the changed entry must come");

  changes = log.Update(Entries(2, false), 2);
  Expect(changes.revision == 3 && changes.changed.empty() && changes.removed.size() == 1 &&
             changes.removed.front().first == "plane" && changes.removed.front().second == "beta",
         "the removed entry did not come");

  changes = log.Update(Entries(2, false), 1);
  Expect(!changes.full && changes.changed == std::vector<std::size_t>{0} &&
             changes.removed.size() == 1,
         "an older client did not get all changes after its revision");

  changes = log.Update(Entries(2, false), 99);
  Expect(changes.full, "a revision from the future did not give a full answer");
  changes = log.Update(Entries(2, false), 0);
  Expect(changes.full, "a revision before the log did not give a full answer");

  // A removed entry that comes back gets a new revision.
  changes = log.Update(Entries(2, true), 3);
  Expect(changes.revision == 4 && changes.changed == std::vector<std::size_t>{1} &&
             changes.removed.empty(),
         "a returned entry did not come as changed");
  std::cout << "ok: campus-revision-log\n";
}

naim::DesiredState RenderPlane(const std::string& name, const std::string& node,
                               const std::optional<std::string>& district, bool office) {
  json value{{"version", 2},
             {"plane_name", name},
             {"plane_mode", "llm"},
             {"placement", {{"execution_node", node}}},
             {"model",
              {{"source", {{"type", "local"}, {"path", "/models/qwen"}}},
               {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
               {"served_model_name", name + "-model"}}},
             {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
             {"infer", {{"replicas", 1}}},
             {"app", {{"enabled", false}}}};
  if (district.has_value()) {
    value["district"] = *district;
  }
  if (office) {
    value["office"] = json{{"enabled", true},
                           {"roles", json::array({{{"name", "operator"},
                                                   {"prompt", "You do the work."}}})}};
  }
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  return naim::DesiredStateV2Renderer::Render(value);
}

void SeedHost(naim::ControllerStore& store, const std::string& node, const std::string& pool) {
  naim::RegisteredHostRecord host;
  host.node_name = node;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  store.UpsertRegisteredHost(host);
  if (!pool.empty()) {
    Expect(store.UpdateRegisteredHostPool(node, pool), "the pool was not stored");
  }
}

void SeedObservation(naim::ControllerStore& store, const std::string& node,
                     const std::vector<naim::RuntimeProcessStatus>& statuses,
                     int temperature_c) {
  naim::HostObservation observation;
  observation.node_name = node;
  observation.status = naim::HostObservationStatus::Applied;
  observation.heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  observation.instance_runtime_json = naim::SerializeRuntimeStatusListJson(statuses);
  naim::GpuTelemetrySnapshot gpu;
  gpu.source = "test";
  gpu.collected_at = observation.heartbeat_at;
  naim::GpuDeviceTelemetry device;
  device.gpu_device = "0";
  device.total_vram_mb = 24576;
  device.gpu_utilization_pct = 40;
  device.temperature_c = temperature_c;
  device.temperature_available = true;
  gpu.devices.push_back(device);
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
  store.UpsertHostObservation(observation);
}

const json& FindByName(const json& items, const std::string& name) {
  for (const auto& item : items) {
    if (item.at("name") == name) {
      return item;
    }
  }
  throw std::runtime_error("campus_service_tests: entry not found: " + name);
}

void TestCampusPayload() {
  const auto db_path = MakeTempDbPath("payload");
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto alpha = RenderPlane("alpha", "n1", std::string("Research"), true);
  store.ReplaceDesiredState(alpha, 1);
  store.ReplaceDesiredState(RenderPlane("beta", "n2", std::nullopt, false), 1);
  for (const auto* plane : {"alpha", "beta"}) {
    store.UpdatePlaneState(plane, "running");
    store.UpdatePlaneAppliedGeneration(plane, 1);
  }
  SeedHost(store, "n1", "rack-a");
  SeedHost(store, "n2", "");

  std::string office_instance;
  for (const auto& instance : alpha.instances) {
    if (instance.role == naim::InstanceRole::Office) {
      office_instance = instance.name;
    }
  }
  Expect(!office_instance.empty(), "the test plane has no office");
  naim::RuntimeProcessStatus office;
  office.plane_name = "alpha";
  office.instance_name = office_instance;
  office.instance_role = "office";
  office.node_name = "n1";
  office.runtime_phase = "running";
  office.ready = true;
  office.office = naim::OfficeRuntimeSummary{5, 2, 1, 2, 0, 3, 1, 4};
  SeedObservation(store, "n1", {office}, 60);
  SeedObservation(store, "n2", {}, 90);

  naim::controller::CampusService service;
  const auto full = service.BuildPayload(db_path, 300, std::nullopt, std::nullopt);
  Expect(full.at("contract") == "naim-campus/1" && full.at("full") == true,
         "the first answer is not a full campus");
  const auto& totals = full.at("totals");
  Expect(totals.at("planes") == 2 && totals.at("districts") == 2 && totals.at("plants") == 2 &&
             totals.at("nodes") == 2 && totals.at("gpus") == 2 && totals.at("hot_nodes") == 1 &&
             totals.at("agents") == 5 && totals.at("needs") == 4,
         "the site totals are wrong: " + totals.dump());

  const auto& alpha_entry = FindByName(full.at("planes"), "alpha");
  Expect(alpha_entry.at("district") == "Research" && alpha_entry.at("status") == "ok" &&
             alpha_entry.at("plants") == json::array({"rack-a"}) &&
             alpha_entry.at("needs") == 4 && alpha_entry.at("office").at("working") == 2,
         "the alpha plane entry is wrong: " + alpha_entry.dump());
  const auto& beta_entry = FindByName(full.at("planes"), "beta");
  Expect(beta_entry.at("district") == "Other" && beta_entry.at("status") == "slow" &&
             beta_entry.at("reasons") == json::array({"hot_node:n2"}) &&
             beta_entry.at("office").is_null() && beta_entry.at("plants") == json::array({"n2"}),
         "the beta plane entry is wrong: " + beta_entry.dump());
  const auto& plant = FindByName(full.at("plants"), "rack-a");
  Expect(plant.at("node_count") == 1 && plant.at("load_pct") == 40 &&
             plant.at("districts") == json::array({"Research"}),
         "the rack-a plant entry is wrong: " + plant.dump());
  const auto& district = FindByName(full.at("districts"), "Research");
  Expect(district.at("planes") == 1 && district.at("pending_approvals") == 3 &&
             district.at("statuses").at("ok") == 1,
         "the Research district entry is wrong: " + district.dump());

  const std::string epoch = full.at("epoch").get<std::string>();
  const auto revision = full.at("revision").get<std::int64_t>();
  auto delta = service.BuildPayload(db_path, 300, revision, epoch);
  Expect(delta.at("full") == false && delta.at("planes").empty() &&
             delta.at("districts").empty() && delta.at("plants").empty(),
         "an unchanged campus gave changes: " + delta.dump());

  store.UpdatePlaneState("alpha", "stopped");
  delta = service.BuildPayload(db_path, 300, revision, epoch);
  Expect(delta.at("full") == false && delta.at("revision") == revision + 1 &&
             delta.at("planes").size() == 1 && delta.at("planes").at(0).at("name") == "alpha" &&
             delta.at("planes").at(0).at("status") == "stopped" &&
             delta.at("districts").size() == 1 && delta.at("plants").empty(),
         "the delta after a stop is wrong: " + delta.dump());

  store.DeletePlane("beta");
  delta = service.BuildPayload(db_path, 300, revision + 1, epoch);
  Expect(delta.at("removed").at("planes") == json::array({"beta"}) &&
             delta.at("removed").at("districts") == json::array({"Other"}),
         "the removed plane and district did not come: " + delta.dump());

  const auto other_epoch = service.BuildPayload(db_path, 300, revision, std::string("old"));
  Expect(other_epoch.at("full") == true, "a different epoch did not give a full answer");
  std::cout << "ok: campus-payload\n";
}

}  // namespace

int campus_service_tests() {
  TestStatusPolicy();
  TestRevisionLog();
  TestCampusPayload();
  std::cout << "campus service tests passed\n";
  return 0;
}
