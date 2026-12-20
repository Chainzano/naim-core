#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/control/plane/plane_mutation_service.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/plane_generation_conflict.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/sqlite_store.h"

namespace {

namespace fs = std::filesystem;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct Fixture {
  Fixture() {
    root = fs::temp_directory_path() /
           ("plane-model-members-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  fs::path root;
  std::string db_path;
};

json ModelBlock(const std::string& served_name) {
  return json{{"source", {{"type", "local"}, {"path", "/models/inkling"}}},
              {"materialization", {{"mode", "reference"}, {"local_path", "/models/inkling"}}},
              {"served_model_name", served_name}};
}

json Plane(bool with_member) {
  json plane{
      {"version", 2},
      {"plane_name", "sampleapp-demo-shared"},
      {"plane_mode", "llm"},
      {"protected", true},
      {"model", ModelBlock("sampleapp-classifier")},
      {"runtime",
       {{"engine", "vllm"}, {"distributed_backend", "mp"}, {"workers", 1}, {"max_num_seqs", 1}}},
      {"resources", {{"worker", {{"share_mode", "shared"}, {"gpu_fraction", 0.45}}}}},
  };
  if (with_member) {
    plane["models"] = json::array({{{"name", "planner"}, {"model", ModelBlock("sampleapp-planner")}}});
  }
  return plane;
}

// A mutation service that stores staged states and records member deletions. The
// check refuses each plane that `refused` names.
naim::controller::PlaneMutationService MakeService(std::set<std::string>* staged,
                                                   const std::string* refused = nullptr) {
  naim::controller::PlaneMutationService::Deps deps;
  deps.apply_desired_state = [staged](std::ostream&, const std::string& db_path,
                                      const naim::DesiredState& desired_state,
                                      const std::string&, const std::string&,
                                      std::optional<int>) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.ReplaceDesiredState(desired_state);
    staged->insert(desired_state.plane_name);
    return 0;
  };
  deps.check_desired_state = [refused](const std::string&, const naim::DesiredState& state,
                                       const std::string&) {
    if (refused != nullptr && state.plane_name == *refused) {
      throw naim::PlaneRequestRefused("no place for " + state.plane_name);
    }
  };
  deps.make_plane_service = [](const std::string&) -> naim::controller::PlaneService {
    throw std::runtime_error("delete member plane requested");
  };
  deps.enable_runtime_sync_after_apply = false;
  return naim::controller::PlaneMutationService(std::move(deps),
                                                naim::test::kDefaultSettings.control.node_names);
}

void TestMembersAreStagedWithTheirPlane() {
  Fixture fixture;
  std::set<std::string> staged;
  const auto service = MakeService(&staged);
  const auto result = service.ExecuteUpsertPlaneStateAction(
      fixture.db_path, Plane(true).dump(), "/tmp/artifacts", std::nullopt, "api/v2");
  Expect(result.exit_code == 0, "the plane is staged");
  Expect(staged == std::set<std::string>{"sampleapp-demo-shared", "sampleapp-demo-shared--planner"},
         "the plane and its model member are staged");
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  const auto member = store.LoadDesiredState("sampleapp-demo-shared--planner");
  Expect(member.has_value() && member->parent_plane == "sampleapp-demo-shared",
         "the member plane names its parent");
  Expect(member->bootstrap_model.has_value() &&
             member->bootstrap_model->served_model_name == "sampleapp-planner",
         "the member plane serves its model");
  const auto parent = store.LoadDesiredState("sampleapp-demo-shared");
  Expect(parent.has_value() && !parent->model_members_json.empty(),
         "the stored plane keeps its models");

  staged.clear();
  (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, Plane(true).dump(), "/tmp/artifacts",
                                              std::nullopt, "api/v2");
  Expect(staged == std::set<std::string>{"sampleapp-demo-shared"},
         "an unchanged member is not staged again");

  staged.clear();
  auto changed = Plane(true);
  changed["models"][0]["runtime"] = {{"max_model_len", 16384}};
  (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, changed.dump(), "/tmp/artifacts",
                                              std::nullopt, "api/v2");
  Expect(staged.contains("sampleapp-demo-shared--planner"), "a changed member is staged again");
}

void TestRefusedModelSavesNothing() {
  Fixture fixture;
  std::set<std::string> staged;
  const std::string refused = "sampleapp-demo-shared--planner";
  const auto service = MakeService(&staged, &refused);
  const auto save = [&](const json& plane) {
    try {
      (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, plane.dump(), "/tmp/artifacts",
                                                  std::nullopt, "api/v2");
    } catch (const naim::PlaneRequestRefused& error) {
      return std::string(error.what());
    }
    return std::string();
  };
  naim::ControllerStore store(fixture.db_path);
  for (int attempt = 0; attempt < 2; ++attempt) {
    Expect(save(Plane(true)) == "no place for " + refused, "the reason of the model");
    Expect(staged.empty() && store.LoadPlanes().empty(), "a refused model leaves a plane");
  }
  Expect(save(Plane(false)).empty(), "the plane without the model");
  const auto generation = store.LoadPlane("sampleapp-demo-shared")->generation;
  staged.clear();
  Expect(save(Plane(true)) == "no place for " + refused, "the reason in a change");
  Expect(staged.empty() && store.LoadPlanes().size() == 1 &&
             store.LoadPlane("sampleapp-demo-shared")->generation == generation,
         "a refused model changes its plane");
}

void TestRemovedModelDeletesItsMember() {
  Fixture fixture;
  std::set<std::string> staged;
  const auto service = MakeService(&staged);
  (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, Plane(true).dump(),
                                              "/tmp/artifacts", std::nullopt, "api/v2");
  try {
    (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, Plane(false).dump(),
                                                "/tmp/artifacts", std::nullopt, "api/v2");
  } catch (const std::exception& error) {
    Expect(std::string(error.what()) == "delete member plane requested",
           std::string("unexpected error: ") + error.what());
    return;
  }
  throw std::runtime_error("a removed model must delete its member plane");
}

// Many clients read the same generation and save at the same time. One save
// wins, also without the lock of the plane, as from two processes.
void TestOneSaveForEachGeneration() {
  Fixture fixture;
  naim::ControllerStore(fixture.db_path).Initialize();
  const auto state = naim::DesiredStateV2Renderer::Render(Plane(false));
  std::atomic<int> saved = 0;
  std::atomic<int> refused = 0;
  {
    std::vector<std::jthread> clients;
    for (int client = 0; client < 8; ++client) {
      clients.emplace_back([&] {
        naim::ControllerStore store(fixture.db_path);
        store.Initialize();
        for (int generation = 0; generation < 10; ++generation) {
          try {
            store.ReplaceDesiredState(state, generation + 1, 0, generation);
            ++saved;
          } catch (const naim::PlaneGenerationConflict&) {
            ++refused;
          }
        }
      });
    }
  }
  naim::ControllerStore store(fixture.db_path);
  Expect(saved == *store.LoadDesiredGeneration(state.plane_name),
         "each generation has one save: " + std::to_string(saved));
  Expect(saved + refused == 80, "each other save is refused");
}

void TestExpectedGenerationReachesTheSave() {
  Fixture fixture;
  std::vector<std::pair<std::string, std::optional<int>>> saves;
  naim::controller::PlaneMutationService::Deps deps;
  deps.apply_desired_state = [&](std::ostream&, const std::string&,
                                 const naim::DesiredState& state, const std::string&,
                                 const std::string&, std::optional<int> expected) {
    saves.emplace_back(state.plane_name, expected);
    return 0;
  };
  deps.check_desired_state = [](const std::string&, const naim::DesiredState&,
                                const std::string&) {};
  deps.enable_runtime_sync_after_apply = false;
  const naim::controller::PlaneMutationService service(
      std::move(deps), naim::test::kDefaultSettings.control.node_names);
  (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, Plane(true).dump(), "/tmp/artifacts",
                                              std::nullopt, "api/v2", 7);
  Expect(saves == std::vector<std::pair<std::string, std::optional<int>>>{
                      {"sampleapp-demo-shared", 7}, {"sampleapp-demo-shared--planner", std::nullopt}},
         "the generation is that of the plane, not of its models");
}

void TestMemberCannotChangeAlone() {
  Fixture fixture;
  std::set<std::string> staged;
  const auto service = MakeService(&staged);
  auto member = Plane(false);
  member["plane_name"] = "sampleapp-demo-shared--planner";
  member["parent_plane"] = "sampleapp-demo-shared";
  try {
    (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, member.dump(), "/tmp/artifacts",
                                                std::nullopt, "api/v2");
  } catch (const naim::PlaneRequestRefused& error) {
    Expect(std::string(error.what()).find("is a model of plane 'sampleapp-demo-shared'") !=
               std::string::npos,
           std::string("unexpected error: ") + error.what());
    Expect(staged.empty(), "a refused member is not staged");
    return;
  }
  throw std::runtime_error("a member plane must not change on its own");
}

void TestCheckReadsMembersAndSavesNothing() {
  Fixture fixture;
  std::vector<std::string> checked;
  naim::controller::PlaneMutationService::Deps deps;
  deps.check_desired_state = [&](const std::string&, const naim::DesiredState& state,
                                 const std::string&) {
    checked.push_back(state.plane_name);
    if (state.plane_name.ends_with("--planner")) {
      throw std::runtime_error("no place for the planner");
    }
  };
  const naim::controller::PlaneMutationService service(
      std::move(deps), naim::test::kDefaultSettings.control.node_names);
  const auto check = [&](const json& plane, const std::optional<std::string>& expected) {
    const auto answer = service.ValidatePlaneState(fixture.db_path, plane.dump(),
                                                   "/tmp/artifacts", expected, "api/v2");
    return answer.at("valid") == true ? std::string()
                                      : answer.at("errors").at(0).get<std::string>();
  };
  Expect(check(Plane(false), std::nullopt).empty(), "a good plane passes");
  Expect(check(Plane(true), std::nullopt) == "no place for the planner",
         "the reason of a member is the reason of its plane");
  Expect(checked == std::vector<std::string>(
                        {"sampleapp-demo-shared", "sampleapp-demo-shared", "sampleapp-demo-shared--planner"}),
         "the plane and its new members are checked");
  Expect(check(Plane(false), "other").starts_with("plane name mismatch"), "another plane");
  auto member = Plane(false);
  member["plane_name"] = "sampleapp-demo-shared--planner";
  member["parent_plane"] = "sampleapp-demo-shared";
  Expect(check(member, std::nullopt).contains("is a model of plane"), "a member alone");
  naim::ControllerStore store(fixture.db_path);
  Expect(store.LoadPlanes().empty(), "a check saves nothing");
}

// The answer of a check names the data that a change removes.
void TestWarnings() {
  Fixture fixture;
  naim::controller::PlaneMutationService::Deps deps;
  deps.check_desired_state = [](const std::string&, const naim::DesiredState&,
                                const std::string&) {};
  const naim::controller::PlaneMutationService service(
      std::move(deps), naim::test::kDefaultSettings.control.node_names);
  const auto check = [&](const json& plane) {
    return service.ValidatePlaneState(fixture.db_path, plane.dump(), "/tmp/artifacts",
                                      std::nullopt, "api/v2");
  };
  auto with_skills = Plane(false);
  with_skills["skills"]["enabled"] = true;
  auto answer = check(with_skills);
  Expect(answer.at("valid") == true && answer.at("warnings").empty(),
         "a new plane has a warning: " + answer.dump());

  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(with_skills), 1, 0);
  Expect(check(with_skills).at("warnings").empty(), "an equal plane has a warning");
  answer = check(Plane(false));
  Expect(answer.at("valid") == true && answer.at("warnings").size() == 1 &&
             answer.at("warnings").at(0).at("code") == "data_not_used" &&
             answer.at("warnings").at(0).at("detaches_data") == true,
         "the loss of the data is not shown: " + answer.dump());
  auto moved = with_skills;
  moved["placement"]["execution_node"] = "node-b";
  answer = check(moved);
  Expect(answer.at("warnings").size() == 1 &&
             answer.at("warnings").at(0).at("code") == "data_stays_on_node" &&
             answer.at("warnings").at(0).at("message").get<std::string>().contains("node-b"),
         "the move away from the data is not shown: " + answer.dump());
  auto no_value = Plane(false);
  no_value["runtime"]["quantization"] = nullptr;
  Expect(check(no_value).at("valid") == true, "a field with null is refused");

  auto advice = Plane(false);
  advice["apps"] = {{{"name", "one"}, {"image", "example"}}};
  answer = check(advice);
  bool command = false;
  for (const auto& warning : answer.at("warnings")) {
    command = command || (warning.at("code") == "no_start_command" &&
                          warning.at("detaches_data") == false);
  }
  Expect(command, "the advice is not shown: " + answer.dump());
  Expect(check({{"plane_name", 1}}).at("valid") == false, "a wrong plane is valid");
}

// An empty mode is refused in a change, but a stored plane with it still loads.
void TestEmptyPlaneMode() {
  Fixture fixture;
  naim::controller::PlaneMutationService::Deps deps;
  deps.check_desired_state = [](const std::string&, const naim::DesiredState&,
                                const std::string&) {};
  const naim::controller::PlaneMutationService service(
      std::move(deps), naim::test::kDefaultSettings.control.node_names);
  auto plane = Plane(false);
  plane["plane_mode"] = "";
  plane.erase("model");
  Expect(naim::DesiredStateV2Renderer::Render(plane).plane_mode == naim::PlaneMode::Compute,
         "a stored plane with an empty mode does not load");
  const auto answer = service.ValidatePlaneState(fixture.db_path, plane.dump(), "/tmp/artifacts",
                                                 std::nullopt, "api/v2");
  Expect(answer.at("valid") == false && answer.at("errors").size() == 1 &&
             answer.at("errors").at(0) ==
                 "desired-state v2 plane_mode must be 'llm' or 'compute'",
         "an empty mode is not refused: " + answer.dump());
}

void TestRestartRequired() {
  using naim::controller::PlaneMutationService;
  Fixture fixture;
  std::set<std::string> staged;
  const std::string name = "sampleapp-demo-shared";
  const auto service = MakeService(&staged);
  const auto save = [&](const json& plane) {
    (void)service.ExecuteUpsertPlaneStateAction(fixture.db_path, plane.dump(), "/tmp/artifacts",
                                                std::nullopt, "api/v2");
  };
  Expect(!PlaneMutationService::RestartRequired(fixture.db_path, name), "an unknown plane");
  save(Plane(false));
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  const auto generation = store.LoadPlane(name)->generation;
  Expect(!PlaneMutationService::RestartRequired(fixture.db_path, name), "a stopped plane");
  Expect(store.UpdatePlaneState(name, "running"), "the plane runs");
  Expect(store.UpdatePlaneAppliedGeneration(name, generation), "the generation is applied");
  Expect(!PlaneMutationService::RestartRequired(fixture.db_path, name), "nothing changed");
  store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(Plane(false)), generation + 1, 0);
  Expect(PlaneMutationService::RestartRequired(fixture.db_path, name),
         "a running plane with a newer saved state needs a restart");
}

}  // namespace

int plane_model_members_tests() {
  TestMembersAreStagedWithTheirPlane();
  TestRefusedModelSavesNothing();
  TestRemovedModelDeletesItsMember();
  TestMemberCannotChangeAlone();
  TestOneSaveForEachGeneration();
  TestExpectedGenerationReachesTheSave();
  TestCheckReadsMembersAndSavesNothing();
  TestWarnings();
  TestEmptyPlaneMode();
  TestRestartRequired();
  std::cout << "plane_model_members_tests passed\n";
  return 0;
}
