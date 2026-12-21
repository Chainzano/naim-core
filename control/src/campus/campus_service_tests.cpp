#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/campus/campus_inbox_service.h"
#include "naim/control/campus/campus_office_client.h"
#include "naim/control/campus/campus_plane_status_policy.h"
#include "naim/control/campus/campus_request_error.h"
#include "naim/control/campus/campus_revision_log.h"
#include "naim/control/campus/campus_rollout_service.h"
#include "naim/control/campus/campus_service.h"
#include "naim/control/campus/campus_snapshot_builder.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

using naim::HttpResponse;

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
  naim::OfficeInboxItem permit;
  permit.kind = "approval";
  permit.id = "approval-1";
  permit.approval_kind = "action";
  permit.tool = "file_delete";
  permit.risk = "high";
  permit.arguments_json = R"({"path":"/tmp/x"})";
  permit.text = "agent-1 wants to run file_delete";
  office.office->inbox.push_back(permit);
  SeedObservation(store, "n1", {office}, 60);
  SeedObservation(store, "n2", {}, 90);

  const auto snapshot = naim::controller::CampusSnapshotBuilder{}.Build(db_path, 300);
  Expect(snapshot.inbox.size() == 1 && snapshot.inbox.at(0).at("plane") == "alpha" &&
             snapshot.inbox.at(0).at("district") == "Research" &&
             snapshot.inbox.at(0).at("arguments").at("path") == "/tmp/x" &&
             snapshot.inbox_planes.size() == 1 &&
             snapshot.inbox_planes.at(0).at("pending_approvals") == 3 &&
             snapshot.inbox_planes.at(0).at("shown") == 1,
         "the campus inbox is wrong: " + snapshot.inbox.dump());

  naim::controller::CampusService service;
  // Leader-election integration: the payload reports the elected leader.
  service.SetNetworkLeaderProvider(
      []() -> std::optional<std::string> { return std::string("ctrl-leader"); });
  const auto full = service.BuildPayload(db_path, 300, std::nullopt, std::nullopt);
  Expect(full.at("network_leader") == "ctrl-leader",
         "the campus payload reports the elected network leader: " + full.dump());
  naim::controller::CampusService plain_service;
  const auto plain = plain_service.BuildPayload(db_path, 300, std::nullopt,
                                                std::nullopt);
  Expect(plain.at("network_leader").is_null(),
         "without a leader provider the campus reports null: " + plain.dump());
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

// Test offices: each POST is recorded as the plane, the path and the body.
// Plane "a" has `office_a` as its desired office.
class FakeOffices final : public naim::controller::ICampusOfficeClient {
 public:
  HttpResponse Post(const std::string& plane, const std::string& path,
                    const json& body) const override {
    calls.push_back(plane + path + " " + body.dump());
    HttpResponse response;
    response.status_code = refusing.contains(plane) ? 409 : 200;
    response.body = refusing.contains(plane) ? R"({"error":"office_busy"})" : "{}";
    return response;
  }
  json DesiredOffice(const std::string& plane) const override {
    return plane == "a" ? office_a : json::object();
  }

  mutable std::vector<std::string> calls;
  std::set<std::string> refusing;
  json office_a = json::object();
};

template <typename Function>
std::string ErrorCode(Function function) {
  try {
    function();
  } catch (const naim::controller::CampusRequestError& error) {
    return error.code();
  }
  return "";
}

void TestInboxActions() {
  using naim::controller::CampusInboxService;
  const json inbox = json::array(
      {{{"plane", "a"}, {"kind", "approval"}, {"id", "p1"}, {"approval_kind", "action"},
        {"tool", "service_restart"}, {"risk", "normal"}, {"arguments", {{"service", "web"}}}},
       {{"plane", "a"}, {"kind", "approval"}, {"id", "p2"}, {"approval_kind", "action"},
        {"tool", "file_delete"}, {"risk", "high"}, {"arguments", {{"path", "/tmp/x"}}}},
       {{"plane", "b"}, {"kind", "approval"}, {"id", "p3"}, {"approval_kind", "action"},
        {"tool", "file_delete"}, {"risk", "high"}, {"arguments", {{"path", "/etc"}}}},
       {{"plane", "b"}, {"kind", "approval"}, {"id", "p4"}, {"approval_kind", "role"},
        {"tool", ""}, {"risk", "high"}, {"arguments", json::object()}}});
  const json rule{{"tool", "file_delete"},
                  {"arguments", {{"path", json::array({"/tmp/x", "/etc"})}}}};
  const json office_a{{"policies", {{"dangerous", {{"allow", json::array({rule})}}}}}};
  Expect(CampusInboxService::RuleMatches(rule, inbox.at(1)) &&
             CampusInboxService::RuleMatches(rule, inbox.at(2)) &&
             !CampusInboxService::RuleMatches(rule, inbox.at(0)) &&
             !CampusInboxService::RuleMatches(rule, inbox.at(3)),
         "the rule match is wrong");
  Expect(CampusInboxService::PolicyHasRule(office_a, rule) &&
             CampusInboxService::PolicyHasRule(
                 office_a, {{"tool", "file_delete"},
                            {"arguments", {{"path", json::array({"/etc", "/tmp/x"})}}}}) &&
             !CampusInboxService::PolicyHasRule(json::object(), rule),
         "the policy rule check is wrong");

  FakeOffices offices;
  offices.office_a = office_a;
  const CampusInboxService service(offices);
  const auto items = [](std::initializer_list<std::pair<const char*, const char*>> list) {
    json result = json::array();
    for (const auto& [plane, id] : list) result.push_back({{"plane", plane}, {"id", id}});
    return result;
  };
  // A rejection and a single signature need no rule.
  auto result = service.Decide(
      {{"decision", "reject"}, {"items", items({{"a", "p2"}, {"b", "p3"}, {"b", "p4"}})}}, inbox);
  Expect(result.at("done") == 3 && offices.calls.size() == 3 &&
             offices.calls.at(0) == R"(a/approvals/p2 {"decision":"reject"})",
         "the group rejection did not go to each office");
  result = service.Decide({{"decision", "approve"}, {"items", items({{"b", "p3"}})}},
                                      inbox);
  Expect(result.at("done") == 1, "a single high-risk signature was refused");

  // A group signature of high-risk items needs a rule in the policy of each plane.
  std::string code;
  try {
    service.Decide(
        {{"decision", "approve"}, {"items", items({{"a", "p1"}, {"a", "p2"}, {"b", "p4"}, {"c", "x"}})}},
        inbox);
  } catch (const naim::controller::CampusRequestError& error) {
    code = error.code();
    const auto& refused = error.details().at("items");
    Expect(error.status() == 409 && refused.size() == 3 &&
               refused.at(0).at("reason") == "high_risk" &&
               refused.at(2).at("reason") == "unknown_item",
           "the refused items are wrong: " + error.details().dump());
  }
  Expect(code == "high_risk_needs_rule", "a group signature of high-risk items was not refused");
  Expect(ErrorCode([&] {
           service.Decide({{"decision", "approve"},
                                       {"items", items({{"a", "p2"}, {"b", "p3"}})},
                                       {"rule", rule}},
                                      inbox);
         }) == "high_risk_needs_rule",
         "a rule that is not in the policy of plane b was accepted");
  offices.calls.clear();
  offices.refusing = {"a"};
  result = service.Decide(
      {{"decision", "approve"}, {"items", items({{"a", "p1"}, {"a", "p2"}})}, {"rule", rule}},
      inbox);
  Expect(result.at("failed") == 2 && result.at("results").at(0).at("error") == "office_busy" &&
             offices.calls.size() == 2,
         "the results do not show the refusal of the office");
  Expect(ErrorCode([&] {
           service.Decide({{"decision", "maybe"}, {"items", items({{"a", "p1"}})}},
                                      inbox);
         }) == "invalid_decision",
         "an unknown decision was accepted");
  Expect(ErrorCode([&] {
           service.Decide({{"decision", "approve"}, {"items", items({{"a", "p1"}, {"a", "p1"}})}},
                                      inbox);
         }) == "invalid_items",
         "a repeated item was accepted");

  offices.calls.clear();
  offices.refusing.clear();
  Expect(ErrorCode([&] {
           service.Answer({{"text", "  "}, {"items", items({{"a", "g1"}})}});
         }) == "invalid_text",
         "an empty answer was accepted");
  result = service.Answer({{"text", "Use the manual"}, {"items", items({{"a", "g1"}, {"b", "g2"}})}});
  Expect(result.at("done") == 2 && offices.calls.at(1) == R"(b/goals/g2/answer {"text":"Use the manual"})",
         "the answer did not go to each goal");
  std::cout << "ok: campus-inbox-actions\n";
}

void TestRollouts() {
  using naim::controller::CampusRolloutService;
  Expect(CampusRolloutService::WaveSize(25, 10) == 3 && CampusRolloutService::WaveSize(5, 10) == 1 &&
             CampusRolloutService::WaveSize(4, 100) == 4,
         "the wave size is wrong");
  const auto db_path = MakeTempDbPath("rollouts");
  FakeOffices offices;
  CampusRolloutService rollouts(db_path, offices);
  std::set<std::string> office_planes;
  json planes = json::array();
  for (int index = 0; index < 25; ++index) {
    const auto name = "p" + std::to_string(index);
    office_planes.insert(name);
    planes.push_back(name);
  }
  Expect(ErrorCode([&] {
           rollouts.Create({{"text", "Check"}, {"planes", {"p1", "nope"}}}, office_planes, 0);
         }) == "planes_without_office",
         "a plane without an office was accepted");
  Expect(ErrorCode([&] {
           rollouts.Create({{"text", "Check"}, {"planes", planes}, {"wave_percent", 0}},
                           office_planes, 0);
         }) == "invalid_wave_percent",
         "a wave of 0% was accepted");
  const auto created =
      rollouts.Create({{"text", "Find the risks of the night"}, {"planes", planes}}, office_planes,
                      1000);
  const auto id = created.at("id").get<std::string>();
  Expect(created.at("state") == "running" && created.at("total") == 25 &&
             !created.contains("planes") && created.at("wave_percent") == 10,
         "the new rollout is wrong: " + created.dump());

  Expect(rollouts.Pump(1000), "the first wave did not go at once");
  Expect(offices.calls.size() == 3 &&
             offices.calls.at(0) ==
                 R"(p0/goals {"origin":"campus-rollout","text":"Find the risks of the night"})",
         "the first wave did not send three goals");
  Expect(!rollouts.Pump(5000), "the next wave went before the gap");
  // 1 refused goal of 3 is above the limit of 20%: the rollout pauses.
  offices.refusing = {"p4"};
  Expect(rollouts.Pump(11000), "the second wave did not go after the gap");
  auto listed = rollouts.List(20).at(0);
  Expect(listed.at("sent") == 6 && listed.at("failed") == 1 && listed.at("state") == "paused" &&
             listed.at("reason") == "wave 2: 1 of 3 goals were refused" &&
             listed.at("waves").at(1).at("failures").at(0).at("plane") == "p4",
         "a wave above the failure limit did not pause the rollout: " + listed.dump());
  Expect(!rollouts.Pump(60000), "a paused rollout sent a wave");
  Expect(ErrorCode([&] { rollouts.Control(id, "pause", 60000); }) == "rollout_state",
         "a paused rollout was paused again");
  Expect(rollouts.Control(id, "resume", 60000).at("state") == "running",
         "the rollout did not resume");
  offices.refusing.clear();
  Expect(rollouts.Pump(60000), "the resumed rollout did not send a wave at once");
  Expect(rollouts.Control(id, "stop", 61000).at("state") == "stopped", "the rollout did not stop");
  Expect(!rollouts.Pump(99000), "a stopped rollout sent a wave");
  Expect(ErrorCode([&] { rollouts.Control(id, "resume", 99000); }) == "rollout_state",
         "a stopped rollout resumed");
  Expect(ErrorCode([&] { rollouts.Control("rollout-missing", "stop", 99000); }) ==
             "rollout_not_found",
         "an unknown rollout was found");

  const auto small = rollouts.Create(
      {{"text", "Short"}, {"planes", {"p1", "p2", "p3"}}, {"wave_percent", 50}}, office_planes,
      100000);
  Expect(rollouts.Pump(100000) && rollouts.Pump(110000),
         "the small rollout did not send two waves");
  listed = rollouts.List(20).at(0);
  Expect(listed.at("id") == small.at("id") && listed.at("state") == "done" &&
             listed.at("sent") == 3 && listed.at("waves").size() == 2,
         "the small rollout did not finish: " + listed.dump());
  std::cout << "ok: campus-rollouts\n";
}

}  // namespace

int campus_service_tests() {
  TestStatusPolicy();
  TestRevisionLog();
  TestCampusPayload();
  TestInboxActions();
  TestRollouts();
  std::cout << "campus service tests passed\n";
  return 0;
}
