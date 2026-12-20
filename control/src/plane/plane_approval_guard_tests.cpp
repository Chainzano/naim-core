#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/control/plane/plane_approval_guard.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace {

using naim::controller::PlaneApprovalGuard;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("plane_approval_guard_tests: " + message);
  }
}

json Policies(const std::string& external, const std::string& dangerous) {
  return {{"external", {{"allow", json::array({{{"tool", external}}})}}},
          {"dangerous", {{"allow", json::array({{{"tool", dangerous}}})}}}};
}

json PlaneState(const std::string& name, const json& policies) {
  json state{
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
        {"tools",
         {{"mail", {{"effect", "external"}}},
          {"post", {{"effect", "external"}}},
          {"delete", {{"effect", "dangerous"}}},
          {"format", {{"effect", "dangerous"}}}}}}},
  };
  if (!policies.is_null()) {
    state["office"]["policies"] = policies;
  }
  return state;
}

// Empty: the guard accepts the state.
std::string Refusal(const std::string& db_path, const json& state) {
  try {
    PlaneApprovalGuard::Check(db_path, state);
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

json OldFormat(const json& state) {
  return json::parse(
      naim::SerializeDesiredStateJson(naim::DesiredStateV2Renderer::Render(state)));
}

}  // namespace

int plane_approval_guard_tests() {
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("naim-approval-guard-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(directory);
  const auto db_path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto rules = Policies("mail", "delete");
  store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(PlaneState("demo", rules)), 1, 0);

  auto no_tools = PlaneState("new", nullptr);
  no_tools["office"].erase("tools");
  Expect(Refusal(db_path, no_tools).empty(), "a new plane needs no rules");
  Expect(Refusal(db_path, PlaneState("demo", rules)).empty(), "the same rules are no change");
  auto renamed = PlaneState("demo", rules);
  renamed["model"]["served_model_name"] = "other";
  Expect(Refusal(db_path, renamed).empty(), "other fields can change");
  Expect(Refusal(db_path, OldFormat(renamed)).empty(), "the old format keeps the rules");

  const auto refused = [&](const json& state, const std::string& field) {
    for (const auto& format : {state, OldFormat(state)}) {
      const auto reason = Refusal(db_path, format);
      Expect(reason.starts_with(field + " "),
             "the refusal must name " + field + ": '" + reason + "'");
    }
  };
  refused(PlaneState("demo", Policies("post", "delete")), "office.policies.external");
  refused(PlaneState("demo", Policies("mail", "format")), "office.policies.dangerous");
  refused(PlaneState("demo", nullptr), "office.policies.external");
  refused(PlaneState("new", rules), "office.policies.external");
  refused(PlaneState("new", {{"dangerous", rules.at("dangerous")}}), "office.policies.dangerous");

  const auto changed = [&](const std::string& path, const json& value) {
    auto state = PlaneState("demo", rules);
    state[json::json_pointer(path)] = value;
    return state;
  };
  refused(changed("/office/tools/format/effect", "internal"), "office.tools.format.effect");
  refused(changed("/office/tools/post/effect", "dangerous"), "office.tools.post.effect");
  refused(changed("/office/tools/format/risk", "normal"), "office.tools.format.risk");
  refused(changed("/office/tools/format/description", "Safe."), "office.tools.format.description");
  refused(changed("/office/orchestrator/prompt", "Answer run."), "office.orchestrator.prompt");
  refused(changed("/office/image", "other:latest"), "office.image");
  // The tool is removed and added again under its name.
  auto replaced = PlaneState("demo", rules);
  replaced["office"]["tools"].erase("format");
  Expect(Refusal(db_path, replaced).empty(), "a tool without a rule can go");
  replaced["office"]["tools"]["format"] = {{"effect", "read"}, {"description", "New."}};
  refused(replaced, "office.tools.format.description");
  Expect(Refusal(db_path, changed("/office/tools/format/risk", "high")).empty(),
         "the default value is no change");
  Expect(Refusal(db_path, changed("/office/tools/list", {{"effect", "dangerous"},
                                                         {"description", "Show files."}}))
             .empty(),
         "a new tool with the strictest values is permitted");
  refused(changed("/office/tools/list", {{"effect", "read"}}), "office.tools.list.effect");
  refused(changed("/office/tools/list", {{"effect", "dangerous"}, {"risk", "normal"}}),
          "office.tools.list.risk");
  Expect(Refusal(db_path, changed("/office/limits", {{"max_agents", 4}})).empty(),
         "the limits can change");
  auto own_office = PlaneState("new", nullptr);
  own_office["office"]["tools"] = {{"mail", {{"effect", "dangerous"}}}};
  own_office["office"]["orchestrator"]["prompt"] = "Speak for the house.";
  Expect(Refusal(db_path, own_office).empty(), "a new office has its own prompt");

  const std::string effects = "/skills/programs/model_authoring/allowed_effects";
  const auto with_effects = [&](const std::string& name, const json& value) {
    auto state = name == "demo" ? PlaneState(name, rules) : no_tools;
    state["skills"] = {{"enabled", true}, {"programs", {{"enabled", true}}}};
    state[json::json_pointer(effects)] = value;
    return state;
  };
  const std::string effects_field = "skills.programs.model_authoring.allowed_effects";
  refused(with_effects("demo", {"read", "network"}), effects_field);
  refused(with_effects("new", {"read", "device", "write"}), effects_field);
  Expect(Refusal(db_path, with_effects("demo", {"read", "device"})).empty(),
         "the default effects in another order are no change");

  Expect(!Refusal(db_path, {{"plane_mode", "llm"}}).empty(),
         "a wrong state in the old format is not refused");

  sqlite3* db = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK &&
             sqlite3_exec(db, "UPDATE planes SET desired_state_json = '{damaged';", nullptr, nullptr,
                          nullptr) == SQLITE_OK,
         "the stored state was not changed");
  sqlite3_close(db);
  std::string failure;
  try {
    (void)Refusal(db_path, PlaneState("demo", rules));
  } catch (const std::runtime_error& error) {
    failure = error.what();
  }
  Expect(failure.starts_with("the stored state of plane 'demo' is not readable"),
         "a damaged stored state must not be an error of the request: '" + failure + "'");

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
  std::cout << "plane_approval_guard_tests passed\n";
  return 0;
}
