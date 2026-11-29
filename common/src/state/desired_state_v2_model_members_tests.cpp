#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/desired_state_v2_model_members.h"
#include "naim/state/desired_state_v2_projector.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/state_json.h"

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectRejected(const json& value, const std::string& fragment, const std::string& name) {
  try {
    naim::DesiredStateV2Validator::ValidateOrThrow(value);
  } catch (const std::exception& error) {
    Expect(std::string(error.what()).find(fragment) != std::string::npos,
           name + ": unexpected error: " + error.what());
    return;
  }
  throw std::runtime_error(name + ": the validator accepted an invalid state");
}

json ModelBlock(const std::string& served_name) {
  const std::string path =
      "/mnt/demo-volume/naim/storage/model-directory/OpenUncensored/Inkling-2-Mini-Uncensored";
  return json{{"source", {{"type", "library"}, {"ref", "OpenUncensored/Inkling-2-Mini-Uncensored"},
                          {"path", path}}},
              {"materialization", {{"mode", "reference"}, {"local_path", path}}},
              {"served_model_name", served_name}};
}

json Profile(const std::string& model, bool thinking) {
  return json{{"model", model},
              {"thinking_enabled", thinking},
              {"max_prompt_tokens", 24576},
              {"completion_policy",
               {{"max_continuations", 0},
                {"max_elapsed_time_ms", 150000},
                {"max_tokens", 4096},
                {"max_total_completion_tokens", 4096},
                {"response_mode", "normal"}}}};
}

// Two Inkling 2 Mini models on one shared GPU: the primary classifier and the
// planner (config/v2-multi-model-shared-gpu).
json MultiModelPlane() {
  const json worker_resources{
      {"share_mode", "shared"}, {"gpu_fraction", 0.45}, {"memory_cap_mb", 44000}};
  const json assignments{{"assignments", json::array({{{"node", "buildhost"}, {"gpu_device", "0"}}})}};
  return json{
      {"version", 2},
      {"plane_name", "sampleapp-demo-shared"},
      {"plane_mode", "llm"},
      {"protected", true},
      {"app", {{"enabled", false}}},
      {"model", ModelBlock("sampleapp-classifier")},
      {"runtime",
       {{"engine", "vllm"},
        {"distributed_backend", "mp"},
        {"workers", 1},
        {"tensor_parallel_size", 1},
        {"pipeline_parallel_size", 1},
        {"max_model_len", 32768},
        {"max_num_seqs", 1},
        {"enable_prefix_caching", false},
        {"gpu_memory_utilization", 0.42},
        {"reasoning_parser", "inkling"},
        {"tool_call_parser", "inkling"},
        {"enable_auto_tool_choice", true},
        {"language_model_only", true}}},
      {"topology",
       {{"nodes",
         json::array({{{"name", "buildhost"},
                       {"execution_mode", "mixed"},
                       {"platform", "linux"},
                       {"gpu_memory_mb", {{"0", 97887}}}}})}}},
      {"worker", assignments},
      {"resources", {{"worker", worker_resources}}},
      {"models",
       json::array({{{"name", "planner"},
                     {"model", ModelBlock("sampleapp-planner")},
                     {"runtime", {{"max_model_len", 16384}}},
                     {"worker", assignments},
                     {"resources", {{"worker", worker_resources}}}}})},
      {"interaction",
       {{"default_response_language", "en"},
        {"thinking_enabled", false},
        {"completion_policy",
         {{"max_continuations", 0},
          {"max_elapsed_time_ms", 150000},
          {"max_tokens", 4096},
          {"max_total_completion_tokens", 4096},
          {"response_mode", "normal"}}},
        {"profiles",
         {{"analysis", Profile("primary", false)}, {"action", Profile("planner", true)}}}}},
  };
}

void TestDerivation() {
  const auto parent = MultiModelPlane();
  naim::DesiredStateV2Validator::ValidateOrThrow(parent);
  const auto members = naim::DeriveModelMemberDesiredStatesV2(parent);
  Expect(members.size() == 1, "one member plane");
  const auto& member = members.front();
  Expect(member.at("plane_name") == "sampleapp-demo-shared--planner", "member plane name");
  Expect(member.at("parent_plane") == "sampleapp-demo-shared", "member names its parent");
  Expect(member.at("model").at("served_model_name") == "sampleapp-planner", "member model");
  Expect(member.at("runtime").at("max_model_len") == 16384, "runtime override merges");
  Expect(member.at("runtime").at("reasoning_parser") == "inkling", "runtime keeps parent fields");
  Expect(member.at("protected") == true, "member keeps protection");
  Expect(!member.contains("models"), "member has no models list");
  Expect(!member.contains("app") && !member.contains("apps"), "member runs no applications");
  Expect(member.at("interaction").at("profiles").contains("action"),
         "member keeps the interaction profiles");
  naim::DesiredStateV2Validator::ValidateOrThrow(member);

  const auto rendered = naim::DesiredStateV2Renderer::Render(member);
  Expect(rendered.parent_plane == "sampleapp-demo-shared", "rendered member names its parent");
  Expect(rendered.inference.max_model_len == 16384, "rendered member runtime");
  Expect(rendered.bootstrap_model.has_value() &&
             rendered.bootstrap_model->served_model_name == "sampleapp-planner",
         "rendered member model");
}

void TestRoundTrip() {
  const auto parent = MultiModelPlane();
  const auto rendered = naim::DesiredStateV2Renderer::Render(parent);
  Expect(!rendered.model_members_json.empty(), "rendered parent keeps its models");
  Expect(rendered.interaction->profiles.at("action").model == "planner",
         "rendered profile keeps its model");
  const auto projected = naim::DesiredStateV2Projector::Project(rendered);
  Expect(projected.at("models") == parent.at("models"), "projected models match");
  Expect(projected.at("interaction").at("profiles").at("action").at("model") == "planner",
         "projected profile model");
  const auto stored =
      naim::DeserializeDesiredStateJson(naim::SerializeDesiredStateJson(rendered));
  Expect(stored.model_members_json == rendered.model_members_json,
         "state JSON keeps the models");
  Expect(stored.interaction->profiles.at("action").model == "planner",
         "state JSON keeps the profile model");

  const auto member = naim::DesiredStateV2Renderer::Render(
      naim::DeriveModelMemberDesiredStatesV2(parent).front());
  const auto member_projection = naim::DesiredStateV2Projector::Project(member);
  Expect(member_projection.at("parent_plane") == "sampleapp-demo-shared",
         "projected member names its parent");
}

void TestRequestRouting() {
  const auto parent = naim::DesiredStateV2Renderer::Render(MultiModelPlane());
  Expect(naim::ResolveModelMemberPlane(parent, json{{"interaction_profile", "action"}}) ==
             "sampleapp-demo-shared--planner",
         "the action profile uses the planner");
  Expect(naim::ResolveModelMemberPlane(parent, json{{"interaction_profile", "analysis"}}).empty(),
         "the analysis profile uses the primary model");
  Expect(naim::ResolveModelMemberPlane(parent, json{{"model", "sampleapp-planner"}}) ==
             "sampleapp-demo-shared--planner",
         "the served model name selects the planner");
  Expect(naim::ResolveModelMemberPlane(parent, json{{"model", "planner"}}) ==
             "sampleapp-demo-shared--planner",
         "the model name selects the planner");
  Expect(naim::ResolveModelMemberPlane(parent, json{{"model", "sampleapp-classifier"}}).empty(),
         "the primary served name stays on the parent");
  Expect(naim::ResolveModelMemberPlane(parent, json::object()).empty(),
         "a request without a model uses the primary model");
  const auto single = naim::DesiredStateV2Renderer::Render(
      naim::DeriveModelMemberDesiredStatesV2(MultiModelPlane()).front());
  Expect(naim::ResolveModelMemberPlane(single, json{{"interaction_profile", "action"}}).empty(),
         "a member plane routes nothing further");
}

void TestValidation() {
  auto duplicate = MultiModelPlane();
  duplicate["models"].push_back(duplicate["models"][0]);
  ExpectRejected(duplicate, "must be unique", "duplicate model name");

  auto reserved = MultiModelPlane();
  reserved["models"][0]["name"] = "primary";
  ExpectRejected(reserved, "must be unique", "reserved model name");

  auto unknown_profile_model = MultiModelPlane();
  unknown_profile_model["interaction"]["profiles"]["action"]["model"] = "missing";
  ExpectRejected(unknown_profile_model, "references unknown model", "unknown profile model");

  auto unsupported_field = MultiModelPlane();
  unsupported_field["models"][0]["apps"] = json::array();
  ExpectRejected(unsupported_field, "unsupported field 'apps'", "unsupported entry field");

  auto invalid_member_runtime = MultiModelPlane();
  invalid_member_runtime["models"][0]["runtime"]["gpu_memory_utilization"] = 1.5;
  ExpectRejected(invalid_member_runtime, "sampleapp-demo-shared--planner", "invalid member runtime");

  auto member_with_models = naim::DeriveModelMemberDesiredStatesV2(MultiModelPlane()).front();
  member_with_models["models"] = MultiModelPlane()["models"];
  ExpectRejected(member_with_models, "member plane cannot list models", "nested models");

  auto wrong_parent = naim::DeriveModelMemberDesiredStatesV2(MultiModelPlane()).front();
  wrong_parent["parent_plane"] = "other-plane";
  ExpectRejected(wrong_parent, "parent_plane must name", "wrong parent");

  auto top_level_model = MultiModelPlane();
  top_level_model["interaction"]["model"] = "planner";
  ExpectRejected(top_level_model, "only in interaction profiles", "top-level interaction model");
}

}  // namespace

int desired_state_v2_model_members_tests() {
  const std::pair<const char*, std::function<void()>> cases[] = {
      {"derivation", TestDerivation},
      {"round trip", TestRoundTrip},
      {"request routing", TestRequestRouting},
      {"validation", TestValidation},
  };
  for (const auto& [name, test] : cases) {
    try {
      test();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("desired_state_v2_model_members_tests ") + name +
                               ": " + error.what());
    }
  }
  std::cout << "desired_state_v2_model_members_tests passed\n";
  return 0;
}
