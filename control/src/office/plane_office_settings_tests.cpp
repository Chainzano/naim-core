#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/control/office/plane_office_settings_service.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace {

namespace fs = std::filesystem;
using naim::HttpResponse;
using naim::controller::PlaneMutationService;
using naim::controller::PlaneOfficeSettingsService;
using naim::controller::ServiceOutcome;
using naim::controller::ServiceResult;
using nlohmann::json;

constexpr const char* kPlane = "demo";
constexpr const char* kRoot = "/tmp/artifacts";

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("plane_office_settings_tests: " + message);
  }
}

json PlaneState(const std::string& name) {
  return json{
      {"version", 2},
      {"plane_name", name},
      {"plane_mode", "llm"},
      {"model",
       {{"source", {{"type", "local"}, {"path", "/models/demo"}}},
        {"materialization", {{"mode", "reference"}, {"local_path", "/models/demo"}}},
        {"served_model_name", "demo"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"office",
       {{"enabled", true},
        {"limits", {{"max_agents", 6}, {"max_rounds", 3}}},
        {"tools",
         {{"search", {{"effect", "read"}}},
          {"file_delete", {{"effect", "dangerous"}}},
          {"mail", {{"effect", "external"}}}}},
        {"roles", json::array({{{"name", "operator"},
                                {"prompt", "Run actions."},
                                {"tools", json::array({"file_delete"})},
                                {"agents", 2}},
                               {{"name", "writer"}, {"prompt", "Write."}}})}}},
  };
}

// The controller database with the plane "demo" and a save that takes time.
class Fixture {
 public:
  Fixture()
      : root_(fs::temp_directory_path() /
              ("naim-office-settings-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))),
        db_path((fs::create_directories(root_), root_ / "controller.sqlite").string()),
        planes_(MakePlanes()),
        service(planes_, [this](const std::string&, const std::string&) { return Roles(); }) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(PlaneState(kPlane)), 1);
    auto other = PlaneState("no-office");
    other.erase("office");
    store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(other), 1);
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(root_, error);
  }

  json State() const {
    naim::ControllerStore store(db_path);
    store.Initialize();
    return json::parse(naim::SerializeDesiredStateV2Json(*store.LoadDesiredState(kPlane)));
  }
  json Office() const { return State().at("office"); }
  json Allow() const { return Office().at("policies").at("dangerous").at("allow"); }
  int Generation() const {
    naim::ControllerStore store(db_path);
    store.Initialize();
    return store.LoadPlane(kPlane)->generation;
  }
  ServiceResult Add(const json& rule, const std::string& plane = kPlane) const {
    return service.AddAllowRule(db_path, plane, kRoot, rule);
  }
  ServiceResult Order(const json& order, const std::string& plane = kPlane) const {
    return service.UpdateWorkOrder(db_path, plane, kRoot, order);
  }

 private:
  PlaneMutationService MakePlanes() {
    PlaneMutationService::Deps deps;
    deps.apply_desired_state = [](std::ostream&, const std::string& path,
                                  const naim::DesiredState& state, const std::string&,
                                  const std::string&, std::optional<int>) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      naim::ControllerStore store(path);
      store.Initialize();
      const int generation = store.LoadPlane(state.plane_name)->generation;
      store.ReplaceDesiredState(state, generation + 1);
      return 0;
    };
    deps.make_plane_service = [](const std::string&) -> naim::controller::PlaneService {
      throw std::logic_error("a change of the office needs no plane service");
    };
    deps.check_desired_state = [this](const std::string&, const naim::DesiredState&,
                                      const std::string&) {
      if (!refusal.empty()) {
        throw std::runtime_error(refusal);
      }
    };
    deps.enable_runtime_sync_after_apply = false;
    return PlaneMutationService(std::move(deps), naim::test::kDefaultSettings.control.node_names);
  }
  HttpResponse Roles() {
    ++role_requests;
    HttpResponse answer;
    answer.status_code = office_status;
    answer.body = office_status != 200 ? R"({"error":"office_not_ready"})" : R"({"roles":[
      {"name":"researcher","prompt":"Find facts.","tools":["search","naim_skill_list"],
       "priority":20,"approved":1},
      {"name":"spy","prompt":"Listen.","tools":[],"priority":100,"approved":0}]})";
    return answer;
  }

  fs::path root_;

 public:
  std::string db_path;
  std::string refusal;
  int office_status = 200;
  int role_requests = 0;

 private:
  PlaneMutationService planes_;

 public:
  PlaneOfficeSettingsService service;
};

json Rule(const std::vector<std::string>& paths) {
  return {{"tool", "file_delete"}, {"arguments", {{"path", paths}}}};
}

void ExpectRefused(const ServiceResult& result, ServiceOutcome outcome, const std::string& status,
                   const std::string& label) {
  Expect(result.outcome == outcome && result.payload.value("status", "") == status &&
             !result.payload.value("message", "").empty(),
         label + ": " + result.payload.dump());
}

void TestChangesAtTheSameTime() {
  Fixture fixture;
  constexpr int kRules = 10;
  const auto add = [&](const std::string& name) {
    for (int index = 0; index < kRules; ++index) {
      (void)fixture.Add(Rule({"/" + name + "/" + std::to_string(index)}));
    }
  };
  std::thread first(add, "first");
  std::thread second(add, "second");
  std::thread order([&] {
    for (int index = 0; index < kRules; ++index) {
      (void)fixture.Order({{"max_agents", 10 + index}});
    }
  });
  first.join();
  second.join();
  order.join();
  Expect(fixture.Allow().size() == 2 * kRules, "a rule was lost");
  Expect(fixture.Office().at("limits").at("max_agents") == 10 + kRules - 1,
         "the last work order was lost");
  Expect(fixture.Generation() == 1 + 3 * kRules, "a change was saved twice or not at all");
}

void TestAllowRule() {
  Fixture fixture;
  const auto before = fixture.State();
  auto result = fixture.Add(Rule({"/b", "/a"}));
  Expect(result.outcome == ServiceOutcome::Ok && result.payload.at("changed") == true &&
             result.payload.at("restart_required") == false,
         "the rule was not added: " + result.payload.dump());
  Expect(fixture.Allow() == json::array({Rule({"/a", "/b"})}), "the stored rule is wrong");
  auto after = fixture.State();
  after["office"].erase("policies");
  Expect(after == before, "the rule changed another field of the plane");

  const int generation = fixture.Generation();
  result = fixture.Add(Rule({"/a", "/b", "/a"}));
  Expect(result.payload.at("changed") == false && fixture.Allow().size() == 1 &&
             fixture.Generation() == generation,
         "the same rule made a second entry");
  result = fixture.Add({{"tool", "file_delete"}, {"arguments", json::object()}});
  Expect(result.payload.at("changed") == true && fixture.Allow().size() == 2,
         "a rule for each call of the tool was not added");

  {
    naim::ControllerStore store(fixture.db_path);
    store.Initialize();
    store.UpdatePlaneState(kPlane, "running");
    store.UpdatePlaneAppliedGeneration(kPlane, fixture.Generation());
  }
  Expect(fixture.Add(Rule({"/a", "/b"})).payload.at("restart_required") == false,
         "an equal rule does not need a restart");
  Expect(fixture.Add(Rule({"/c"})).payload.at("restart_required") == true,
         "a running plane needs a restart for a new rule");

  const auto stored = fixture.State();
  for (const auto& body : std::vector<json>{
           json::array(), json::value_t::discarded, {{"tool", "file_delete"}},
           {{"tool", "file_delete"}, {"arguments", {{"path", json::array()}}}},
           {{"tool", "file_delete"}, {"arguments", {{"path", "/a"}}}},
           {{"tool", "file_delete"}, {"arguments", {{"path", json::array({1})}}}},
           {{"tool", "file_delete"}, {"arguments", json::object()}, {"kind", "external"}},
           {{"tool", "unknown"}, {"arguments", json::object()}},
           {{"tool", "mail"}, {"arguments", json::object()}}}) {
    ExpectRefused(fixture.Add(body), ServiceOutcome::InvalidRequest, "bad_request",
                  "a wrong rule was accepted");
  }
  ExpectRefused(fixture.Add(Rule({"/d"}), "ghost"), ServiceOutcome::NotFound, "not_found",
                "an unknown plane");
  ExpectRefused(fixture.Add(Rule({"/d"}), "no-office"), ServiceOutcome::Conflict,
                "office_disabled", "a plane without an office");
  fixture.refusal = "no GPU is free";
  const auto refused = fixture.Add(Rule({"/d"}));
  ExpectRefused(refused, ServiceOutcome::Conflict, "change_refused", "a refused plane");
  Expect(refused.payload.at("message") == "no GPU is free", "the reason is absent");
  {
    naim::ControllerStore store(fixture.db_path);
    store.Initialize();
    store.UpdatePlaneState(kPlane, "deleting");
  }
  ExpectRefused(fixture.Add(Rule({"/d"})), ServiceOutcome::Conflict, "plane_deleting",
                "a plane in deletion");
  Expect(fixture.State() == stored, "a refused rule changed the plane");
}

void TestWorkOrder() {
  Fixture fixture;
  const auto before = fixture.State();
  auto result = fixture.Order({{"agents", {{"operator", 3}}}});
  Expect(result.payload.value("changed", false) && fixture.role_requests == 0,
         "a known role does not need the running office");
  auto expected = before;
  expected["office"]["roles"][0]["agents"] = 3;
  Expect(fixture.State() == expected, "the order changed a field that it does not name");

  result = fixture.Order({{"agents", {{"researcher", 1}, {"operator", 0}}}, {"max_agents", 4}});
  Expect(result.payload.value("changed", false), "the order failed: " + result.payload.dump());
  expected["office"]["roles"][0].erase("agents");
  expected["office"]["roles"].push_back({{"name", "researcher"},
                                         {"prompt", "Find facts."},
                                         {"tools", json::array({"search"})},
                                         {"priority", 20},
                                         {"agents", 1}});
  expected["office"]["limits"]["max_agents"] = 4;
  Expect(fixture.State() == expected, "the new role is wrong: " + fixture.Office().dump());

  const int generation = fixture.Generation();
  for (const auto& same : std::vector<json>{{{"agents", {{"researcher", 1}, {"operator", 0}}}},
                                            {{"agents", {{"spy", 0}}}},
                                            {{"agents", json::object()}}}) {
    Expect(fixture.Order(same).payload.at("changed") == false, "an equal order is no change");
  }
  Expect(fixture.Generation() == generation, "an equal order was saved");

  for (const auto& body : std::vector<json>{
           json::object(), json::value_t::discarded, {{"agents", 3}}, {{"roles", json::array()}},
           {{"agents", {{"operator", 17}}}}, {{"agents", {{"operator", -1}}}},
           {{"agents", {{"operator", 1.5}}}}, {{"agents", {{"operator", "2"}}}},
           {{"agents", {{"operator", 4294967297}}}}, {{"max_agents", 4294967297}},
           {{"max_agents", 33}}, {{"max_active_workers", 5}}, {{"agents", {{"operator", 4}}}},
           {{"agents", {{"spy", 1}}}}, {{"agents", {{"ghost", 1}}}}}) {
    ExpectRefused(fixture.Order(body), ServiceOutcome::InvalidRequest, "bad_request",
                  "a wrong order was accepted: " + body.dump());
  }
  fixture.office_status = 503;
  ExpectRefused(fixture.Order({{"agents", {{"planner", 1}}}}), ServiceOutcome::Conflict,
                "office_unavailable", "a new role without the running office");
  ExpectRefused(fixture.Order({{"agents", {{"operator", 1}}}}, "ghost"), ServiceOutcome::NotFound,
                "not_found", "an unknown plane");
  Expect(fixture.State() == expected, "a refused order changed the plane");
}

}  // namespace

int plane_office_settings_tests() {
  TestChangesAtTheSameTime();
  TestAllowRule();
  TestWorkOrder();
  std::cout << "plane_office_settings_tests passed\n";
  return 0;
}
