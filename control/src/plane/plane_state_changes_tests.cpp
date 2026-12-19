#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/control/plane/plane_state_changes.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

namespace {

using naim::controller::ControllerStateService;
using naim::controller::PlaneStateChanges;
using nlohmann::json;
using Author = PlaneStateChanges::Author;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("plane_state_changes_tests: " + message);
  }
}

// Empty: the request is accepted.
std::string Refusal(const std::function<void()>& request) {
  try {
    request();
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

json PlaneState() {
  return {
      {"version", 2},
      {"plane_name", "demo"},
      {"plane_mode", "llm"},
      {"model",
       {{"source", {{"type", "local"}, {"path", "/models/demo"}}},
        {"materialization", {{"mode", "reference"}, {"local_path", "/models/demo"}}},
        {"served_model_name", "demo"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"app",
       {{"enabled", true},
        {"image", "example/app:1"},
        {"env", {{"APP_TOKEN", "stored-value"}, {"APP_MODE", "normal"}}}}},
  };
}

void TestPatch(const PlaneStateChanges& changes) {
  const ControllerStateService state(naim::test::kDefaultSettings.control);
  const auto patch = [&](const json& value, Author author) {
    return changes.Patch(state, "demo", json{{"patch", value}}.dump(), author);
  };
  const auto patched = patch({{"app", {{"env", {{"APP_MODE", "fast"}}}}}}, Author::kMcpKey);
  Expect(patched.has_value(), "a patch of a plane was not accepted");
  const auto env = patched->at("desired_state_v2").at("app").at("env");
  Expect(env.at("APP_MODE") == "fast" && env.at("APP_TOKEN") == "stored-value",
         "a patch must keep the values that it does not name");
  Expect(Refusal([&] { patch({{"plane_name", "other"}}, Author::kPerson); }) ==
             "a patch cannot change plane_name",
         "a patch renamed the plane");
  Expect(!changes.Patch(state, "missing", "{", Author::kPerson).has_value(),
         "a plane that does not exist must come before the check of the body");
  Expect(Refusal([&] { changes.Patch(state, "demo", "", Author::kPerson); }) ==
             "body.patch must be a JSON object",
         "an empty body has no patch");

  const json rules{
      {"office",
       {{"enabled", true},
        {"policies", {{"external", {{"allow", json::array({{{"tool", "mail"}}})}}}}}}}};
  Expect(Refusal([&] { patch(rules, Author::kMcpKey); }).starts_with("office.policies.external"),
         "an MCP key changed a rule for approvals");
  Expect(Refusal([&] { patch(rules, Author::kPerson); }).empty(),
         "a person must be able to change a rule for approvals");
}

void TestCreate(const PlaneStateChanges& changes) {
  auto state = PlaneState();
  state["plane_name"] = "new";
  state["office"] = {{"enabled", true},
                     {"policies", {{"external", {{"allow", json::array({{{"tool", "mail"}}})}}}}}};
  const json body{{"desired_state_v2", state}, {"expected_generation", 0}};
  Expect(!Refusal([&] { changes.Create(body, Author::kMcpKey); }).empty(),
         "an MCP key made a plane with a rule for approvals");
  const auto upsert = changes.Create(body, Author::kPerson);
  Expect(upsert.desired_state_payload == state && upsert.source_label == "api/v2" &&
             upsert.expected_generation == 0,
         "a person made a different plane");
}

void TestPropose(const PlaneStateChanges& changes) {
  const auto proposal =
      changes.Propose({{"plane_name", "demo"}, {"patch", {{"infer", {{"replicas", 2}}}}}});
  Expect(proposal.upsert.has_value() &&
             proposal.upsert->desired_state_payload.at("infer").at("replicas") == 2,
         "the proposal has no patched state");
  const auto missing =
      changes.Propose({{"plane_name", "missing"}, {"patch", json::object()}});
  Expect(missing.plane_name == "missing" && !missing.upsert.has_value(),
         "a plane that does not exist has a proposal");
  Expect(Refusal([&] { changes.Propose({{"patch", json::object()}}); }) ==
             "a patch needs plane_name",
         "a patch without a plane was accepted");
  Expect(Refusal([&] {
           changes.Propose({{"patch", json::object()}, {"desired_state", json::object()}});
         }) == "the body needs one of patch, desired_state_v2 or desired_state",
         "two states were accepted");
}

}  // namespace

int plane_state_changes_tests() {
  const TestFolder folder("plane-state-changes");
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(PlaneState()), 1, 0);

  const PlaneStateChanges changes(db_path);
  TestPatch(changes);
  TestCreate(changes);
  TestPropose(changes);
  std::cout << "ok: plane-state-changes\n";
  return 0;
}
