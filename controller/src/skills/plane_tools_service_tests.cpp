#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <thread>
#include <tuple>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "interaction/interaction_conversation_service.h"
#include "knowledge/knowledge_owner_identity.h"
#include "knowledge/knowledge_store.h"
#include "interaction/interaction_public_response.h"
#include "interaction/interaction_service.h"
#include "interaction/interaction_text_post_processor.h"
#include "interaction/interaction_upstream_event_parser.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"
#include "plane/plane_mutation_service.h"
#include "skills/plane_skill_catalog_service.h"
#include "skills/plane_tools_service.h"
#include "skills/skills_factory_http_service.h"
#include "skills/skills_factory_service.h"

namespace fs = std::filesystem;

namespace {

using nlohmann::json;
using namespace naim::controller;

void Expect(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

const char* kUsage =
    "## Когда применять\nСчитает данные по запросу.\n## Аргументы\nquery.\n"
    "## Результат\nИтог.\n## Ограничения\nНет.\n";

std::string Base64(const std::string& text) {
  return naim::EncodeBytesBase64(std::vector<unsigned char>(text.begin(), text.end()));
}

json ProgramVersion(const std::string& class_name, const std::vector<std::string>& effects,
                    const json& limits = json::object()) {
  return json{
      {"limits", limits},
      {"kind", "program"},
      {"usage", kUsage},
      {"entrypoint", "skill:" + class_name},
      {"inputSchema",
       {{"type", "object"}, {"properties", {{"query", {{"type", "string"}}}}}}},
      {"outputSchema", {{"type", "object"}}},
      {"effects", effects},
      {"package",
       {{"files",
         {{{"path", "skill.py"}, {"contentBase64", Base64("class " + class_name + ": pass\n")}},
          {{"path", "tests/test_skill.py"}, {"contentBase64", Base64("import unittest\n")}}}}}},
      {"author", {{"model", "test-model"}, {"createdIn", "operator"}}},
  };
}

PlaneMutationService MakeMutationService() {
  PlaneMutationService::Deps deps;
  deps.apply_desired_state = [](const std::string& db_path, const naim::DesiredState& state,
                                const std::string&, const std::string&) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.ReplaceDesiredState(state);
    return 0;
  };
  deps.make_plane_service = [](const std::string&) -> PlaneService {
    throw std::runtime_error("plane service is not used in plane tools tests");
  };
  deps.enable_runtime_sync_after_apply = false;
  return PlaneMutationService(std::move(deps));
}

SkillsFactoryService MakeFactory() {
  return SkillsFactoryService(
      MakeMutationService(),
      [](const std::string&, const std::string&, const std::string& fallback) { return fallback; },
      [](const std::string& action, const json&) {
        return action == "check" ? json{{"passed", true}, {"problems", json::array()}}
                                 : json{{"passed", true}, {"total", 1}, {"failed", 0},
                                        {"skipped", 0}, {"report", "ok"}};
      });
}

const ControllerRequestSupport& RequestSupport() {
  static const ControllerRequestSupport support;
  return support;
}

const std::vector<std::string> kPlaneSkills{"kv-count", "pdf-words", "web-get", "bad-skill",
                                            "ui-skill", "writer",    "notes",   "rogue",
                                            "garbage",  "mixed",     "busy-skill"};

// A plane with approved program skills and fake backends.
struct World {
  explicit World(const std::string& name, bool programs = true) {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    root = fs::temp_directory_path() / ("plane-tools-" + name + "-" + std::to_string(suffix));
    fs::create_directories(root);
    db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto factory = MakeFactory();
    const std::vector<std::pair<std::string, std::vector<std::string>>> programs_list{
        {"kv-count", {"read"}},   {"pdf-words", {"read"}}, {"web-get", {"network"}},
        {"bad-skill", {"read"}},  {"ui-skill", {"device"}}, {"writer", {"write"}},
        {"rogue", {"read"}},      {"garbage", {"read"}},    {"mixed", {"read"}},
        {"busy-skill", {"read"}}};
    for (const auto& [id, effects] : programs_list) {
      factory.CreateSkill(db_path, json{{"id", id}, {"name", id + " name"}});
      factory.CreateVersion(db_path, id,
                            ProgramVersion("Skill", effects,
                                           id == "busy-skill" ? json{{"timeout_ms", 1500}}
                                                              : json::object()));
      factory.ApproveVersion(db_path, id, 1);
    }
    factory.CreateSkill(db_path, json{{"id", "notes"}, {"name", "notes"}});
    factory.CreateVersion(db_path, "notes", json{{"kind", "instructions"}, {"usage", "Notes."}});
    factory.ApproveVersion(db_path, "notes", 1);

    json value{
        {"version", 2},
        {"plane_name", "tools-plane"},
        {"plane_mode", "llm"},
        {"model",
         {{"source", {{"type", "local"}, {"path", "/models/qwen"}}},
          {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
          {"served_model_name", "qwen"}}},
        {"runtime", {{"engine", "llama.cpp"}, {"distributed_backend", "llama_rpc"}, {"workers", 1}}},
        {"infer", {{"replicas", 1}}},
        {"skills", {{"enabled", true}, {"factory_skill_ids", kPlaneSkills}}},
        {"app", {{"enabled", false}}},
    };
    naim::DesiredStateV2Validator::ValidateOrThrow(value);
    auto state = naim::DesiredStateV2Renderer::Render(value);
    store.ReplaceDesiredState(state, 1);
    state.skills->programs_enabled = programs;
    for (const auto& [id, effects] :
         std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"web-get", {"network", "read"}}, {"ui-skill", {"device"}}}) {
      auto binding = *store.LoadPlaneSkillBinding("tools-plane", id);
      binding.allowed_effects = effects;
      store.UpsertPlaneSkillBinding(binding);
    }
    resolution.db_path = db_path;
    resolution.desired_state = state;
    if (!resolution.desired_state.interaction) {
      resolution.desired_state.interaction = naim::InteractionSettings{};
    }
    resolution.status_payload = {{"plane_name", "tools-plane"},
                                 {"served_model_name", "qwen"},
                                 {"active_model_id", "qwen"}};
    resolution.target = ControllerEndpointTarget{};
    resolution.target->raw = "http://127.0.0.1:8080";
    resolution.target->host = "127.0.0.1";
    resolution.target->port = 8080;

    backends.run = [this](const std::string&, const std::string& plane, const json& request,
                          int timeout_ms) { return Run(plane, request, timeout_ms); };
    backends.ctx = [this](const PlaneToolsScope& scope, const std::string& op, const json& args,
                          int) {
      ctx_calls.push_back({op, args});
      ctx_scopes.push_back(scope);
      Expect(scope.desired_state.plane_name == "tools-plane", "the ctx scope names the plane");
      const json receipt{{"op", op}, {"target", "fake"}, {"status", "ok"}, {"bytes", 7},
                         {"at", "now"}};
      if (ctx_fails) throw PlaneCtxError("not_supported", receipt);
      if (op == "knowledge.search") {
        return PlaneCtxReply{json::array({{{"blockId", "b1"}}, {{"blockId", "b2"}}}), receipt};
      }
      return PlaneCtxReply{json{{"title", "Example"}}, receipt};
    };
    backends.revoke = [this](const std::string& db, const std::string& skill_id, int version,
                             const std::string& reason) {
      revoke_reasons.push_back(reason);
      revoker.RevokeVersion(db, skill_id, version, reason);
    };
  }
  ~World() {
    std::error_code error;
    fs::remove_all(root, error);
  }

  PlaneToolsRunnerReply Run(const std::string& plane, const json& request, int timeout_ms) {
    Expect(plane == "tools-plane" && timeout_ms > 0, "the runner gets the plane and a timeout");
    run_requests.push_back(request);
    const auto skill = request.at("chain").back().at("skillId").get<std::string>();
    const auto& journal = request.at("journal");
    const auto suspended = [&](const std::string& op, const json& args, const std::string& effect,
                               const std::string& group) {
      return PlaneToolsRunnerReply{
          200, json{{"status", "suspended"},
                    {"pending", {{"seq", journal.size()}, {"op", op}, {"args", args},
                                 {"effect", effect}, {"group", group}}},
                    {"journal", journal},
                    {"progress", json::array()},
                    {"error", ""},
                    {"violation", ""}}};
    };
    const auto completed = [&](const json& data) {
      return PlaneToolsRunnerReply{
          200, json{{"status", "completed"},
                    {"result", {{"status", "ok"}, {"data", data}, {"message", "done"},
                                {"evidence", json::array()}}},
                    {"journal", journal},
                    {"progress", json::array({{{"stage", "Reading"}, {"percent", 50}}})},
                    {"error", ""},
                    {"violation", ""}}};
    };
    if (skill == "kv-count") {
      if (journal.empty()) return suspended("knowledge.search", {{"query", "x"}}, "read", "knowledge");
      return completed({{"hits", journal.at(0).at("value").size()}});
    }
    if (skill == "web-get") {
      if (journal.empty()) return suspended("http.get", {{"url", "https://example.com"}}, "network", "http");
      return completed({{"ok", journal.at(0).at("ok")}, {"error", journal.at(0).at("error")}});
    }
    if (skill == "pdf-words") {
      if (journal.empty()) {
        return suspended("files.read_bytes", {{"grantId", "g1"}, {"path", "a.pdf"}}, "read", "files");
      }
      if (journal.size() == 1) return suspended("files.list", {{"grantId", "g1"}, {"path", ""}}, "read", "files");
      return completed({{"words", 3}, {"first", journal.at(0).at("value")}});
    }
    if (skill == "ui-skill") return suspended("ui.action", {{"name", "navigate"}}, "device", "ui");
    if (skill == "bad-skill") {
      return PlaneToolsRunnerReply{
          200, json{{"status", "failed"}, {"journal", journal}, {"progress", json::array()},
                    {"error", ""}, {"violation", "output_schema: 'x' is a required property"},
                    {"violationSource", nullptr}}};
    }
    if (skill == "rogue") {
      // The violation names a version outside the chain of this call.
      return PlaneToolsRunnerReply{
          200, json{{"status", "failed"}, {"journal", journal}, {"progress", json::array()},
                    {"error", ""}, {"violation", "journal_mismatch: operation 0"},
                    {"violationSource", {{"skillId", "kv-count"}, {"version", 1}}}}};
    }
    if (skill == "mixed") {
      if (journal.empty()) {
        return suspended("files.read_bytes", {{"grantId", "g1"}, {"path", "a.txt"}}, "read", "files");
      }
      if (journal.size() == 1) return suspended("knowledge.search", {{"query", "y"}}, "read", "knowledge");
      return completed({{"hits", journal.at(1).at("value").size()}});
    }
    if (skill == "busy-skill") {
      if (busy_forever || busy_left > 0) {
        --busy_left;
        return PlaneToolsRunnerReply{503, json{{"error", "busy"}}};
      }
      return completed({{"ok", true}});
    }
    if (skill == "garbage") {
      return PlaneToolsRunnerReply{200, json{{"status", "completed"}, {"result", "oops"},
                                             {"journal", journal}}};
    }
    throw std::runtime_error("unexpected skill " + skill);
  }

  std::shared_ptr<const PlaneTools> Prepare(InteractionRequestContext* context,
                                            std::optional<InteractionValidationError>* error) {
    if (context->owner_kind == "anonymous") context->owner_kind = "user";
    return PlaneTools::Prepare(resolution, *context, backends, error);
  }

  fs::path root;
  std::string db_path;
  PlaneInteractionResolution resolution;
  PlaneToolsBackends backends;
  std::vector<json> run_requests;
  std::vector<std::pair<std::string, json>> ctx_calls;
  std::vector<PlaneToolsScope> ctx_scopes;
  std::vector<std::string> revoke_reasons;
  bool ctx_fails = false;
  int busy_left = 0;
  bool busy_forever = false;
  // Revokes like the operator API without a SkillsFactory upstream.
  SkillsFactoryHttpService revoker{RequestSupport(), MakeFactory()};
};

json Call(const std::string& id, const std::string& name, const json& arguments) {
  return json{{"id", id},
              {"type", "function"},
              {"function", {{"name", name}, {"arguments", arguments.dump()}}}};
}

json ToolCalls(const json& calls) {
  return json{{"role", "assistant"}, {"content", nullptr}, {"tool_calls", calls}};
}

json Text(const std::string& text) { return json{{"role", "assistant"}, {"content", text}}; }

json UserPayload(const std::string& text) {
  return json{{"messages", json::array({{{"role", "user"}, {"content", text}}})},
              {"tools", json::array({{{"type", "function"},
                                      {"function", {{"name", "weather"},
                                                    {"parameters", {{"type", "object"}}}}}}})}};
}

bool HasTool(const json& payload, const std::string& name) {
  for (const auto& tool : payload.value("tools", json::array())) {
    if (tool.at("function").at("name") == name) return true;
  }
  return false;
}

// A model that answers with the scripted assistant messages; the last
// message repeats.
struct FakeModel {
  std::vector<json> replies;
  std::vector<json> requests;

  InteractionSessionExecutor Executor() {
    const InteractionUpstreamEventParser parser;
    const InteractionTextPostProcessor text;
    return InteractionSessionExecutor(
        [this](const auto&, json payload, bool, const auto&, bool) {
          requests.push_back(payload);
          return payload.dump();
        },
        [this](const auto&, const auto&, const auto&, const auto&) {
          const auto& message = replies.at(std::min(requests.size(), replies.size()) - 1);
          const json response{
              {"model", "qwen"},
              {"choices",
               json::array({{{"index", 0},
                             {"message", message},
                             {"finish_reason", message.contains("tool_calls") ? "tool_calls"
                                                                               : "stop"}}})},
              {"usage", {{"prompt_tokens", 3}, {"completion_tokens", 2}, {"total_tokens", 5}}}};
          return InteractionUpstreamResponse{200, response.dump(), {}};
        },
        [parser](const auto& payload) { return parser.ExtractInteractionUsage(payload); },
        [text](const auto& payload) { return text.ExtractInteractionText(payload); },
        [parser](const auto& payload) { return parser.ExtractInteractionFinishReason(payload); },
        [text](const std::string& input, const std::string& marker, bool* seen) {
          return text.RemoveCompletionMarkers(input, marker, seen);
        },
        [](const auto&, int) { return false; }, [](const auto&, const auto&) { return true; },
        [](const json& payload, const auto&, const auto&, bool, int) { return payload; });
  }
};

InteractionRequestContext Context(World& world, json payload,
                                  std::vector<std::string> capabilities = {},
                                  const std::string& owner_kind = "user",
                                  std::optional<std::string> session_id = std::nullopt) {
  InteractionRequestContext context;
  context.request_id = "request-1";
  context.payload = std::move(payload);
  context.naim_ctx_capabilities = std::move(capabilities);
  context.owner_kind = owner_kind;
  context.requested_session_id = std::move(session_id);
  std::optional<InteractionValidationError> error;
  context.plane_tools = world.Prepare(&context, &error);
  if (error) throw std::runtime_error("unexpected plane tools error " + error->code);
  return context;
}

json ToolResult(const json& messages, const std::string& tool_call_id) {
  for (const auto& message : messages) {
    if (message.value("role", "") == "tool" && message.value("tool_call_id", "") == tool_call_id) {
      return json::parse(message.at("content").get<std::string>());
    }
  }
  throw std::runtime_error("no tool result for " + tool_call_id);
}

void TestAvailability() {
  {
    World world("off", false);
    InteractionRequestContext context;
    context.payload = UserPayload("hi");
    std::optional<InteractionValidationError> error;
    Expect(world.Prepare(&context, &error) == nullptr && !error,
           "plane tools need skills.programs.enabled");
  }
  World world("on");
  InteractionRequestContext context;
  context.payload = UserPayload("hi");
  std::optional<InteractionValidationError> error;
  auto tools = world.Prepare(&context, &error);
  Expect(tools != nullptr && tools->skills().size() == 10,
         "every available program skill is a plane tool skill");
  Expect(tools->FindSkill("notes") == nullptr, "instructions skills are not program skills");
  const auto definitions = tools->Definitions();
  Expect(definitions.size() == 2 && definitions.at(0).at("function").at("name") == "skill_read" &&
             definitions.at(1).at("function").at("name") == "skill_run",
         "the plane offers skill_read and skill_run");
  Expect(tools->SystemInstruction().find("\n- kv-count — kv-count name — Считает данные по "
                                         "запросу.") != std::string::npos,
         "the skill index has one line per skill with the first usage line");

  // A disabled binding and a blocked skill are not available.
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  auto binding = *store.LoadPlaneSkillBinding("tools-plane", "kv-count");
  binding.enabled = false;
  store.UpsertPlaneSkillBinding(binding);
  auto skill = *store.LoadSkillsFactorySkill("web-get");
  skill.blocked_reason = "parent revoked";
  store.SaveSkillsFactorySkill(skill);
  tools = world.Prepare(&context, &error);
  Expect(tools->FindSkill("kv-count") == nullptr && tools->FindSkill("web-get") == nullptr &&
             tools->skills().size() == 8,
         "disabled and blocked skills are not offered");

  // Without available program skills there are no plane tools.
  for (const auto& id : {"pdf-words", "bad-skill", "ui-skill", "writer", "rogue", "garbage", "mixed", "busy-skill"}) {
    auto other = *store.LoadPlaneSkillBinding("tools-plane", id);
    other.enabled = false;
    store.UpsertPlaneSkillBinding(other);
  }
  Expect(world.Prepare(&context, &error) == nullptr, "no available program skill: no plane tools");
  std::cout << "ok: plane-tools-availability" << '\n';
}

void TestRequestValidation() {
  for (const auto* protocol : {"default", "public-v1"}) {
    World world(std::string("validation-") + protocol);
    world.resolution.desired_state.interaction->response_protocol = protocol;
    const InteractionRequestValidator validator;
    for (const auto* name : {"skill_run", "skill_read", "naim_ctx"}) {
      auto payload = UserPayload("hi");
      payload["tools"].push_back({{"type", "function"}, {"function", {{"name", name}}}});
      InteractionRequestContext context;
      const auto error = validator.ValidateAndNormalizeRequest(world.resolution, payload, &context);
      Expect(error && error->code == "reserved_plane_tool",
             std::string("a client tool cannot use the plane name ") + name);
    }
    auto payload = UserPayload("hi");
    payload["naim_ctx"] = {{"capabilities", {"files", "ui"}}};
    InteractionRequestContext context;
    Expect(!validator.ValidateAndNormalizeRequest(world.resolution, payload, &context) &&
               context.naim_ctx_capabilities == std::vector<std::string>{"files", "ui"} &&
               !context.payload.contains("naim_ctx"),
           "naim_ctx capabilities are read and removed from the model payload");
    for (const auto& invalid :
         {json{{"capabilities", {"disk"}}}, json{{"capabilities", {"ui", "ui"}}},
          json{{"capabilities", "ui"}}, json{{"other", true}}, json("files")}) {
      payload["naim_ctx"] = invalid;
      InteractionRequestContext rejected;
      const auto error = validator.ValidateAndNormalizeRequest(world.resolution, payload, &rejected);
      Expect(error && error->code == "malformed_request", "invalid naim_ctx is rejected");
    }
  }
  std::cout << "ok: plane-tools-request-validation" << '\n';
}

void TestDefaultLoop() {
  World world("default-loop");
  FakeModel model;
  model.replies = {
      ToolCalls(json::array({Call("read-1", "skill_read", {{"skillId", "kv-count"}})})),
      ToolCalls(json::array(
          {Call("run-1", "skill_run", {{"skillId", "kv-count"}, {"arguments", {{"query", "x"}}}})})),
      Text("Two hits.")};
  auto context = Context(world, UserPayload("count"));
  const auto result = model.Executor().Execute(world.resolution, context);
  Expect(model.requests.size() == 3, "two plane rounds and one answer");
  Expect(HasTool(model.requests.at(0), "skill_run") && HasTool(model.requests.at(0), "weather"),
         "the model gets the plane tools and the client tools");
  const auto& last = model.requests.at(2).at("messages");
  Expect(last.size() == 5, "the running payload keeps the hidden rounds");
  const auto card = ToolResult(last, "read-1");
  Expect(card.at("skillId") == "kv-count" && card.at("version") == 1 &&
             card.at("usage").get<std::string>().find("Когда применять") != std::string::npos &&
             card.at("inputSchema").at("type") == "object" && card.at("effects") == json::array({"read"}),
         "skill_read returns the card of the current version");
  const auto run = ToolResult(last, "run-1");
  Expect(run.at("status") == "ok" && run.at("data").at("hits") == 2, "skill_run returns the result");
  const auto& receipt = run.at("receipt");
  Expect(receipt.at("skillId") == "kv-count" && receipt.at("version") == 1 &&
             receipt.at("packageSha256").get<std::string>().size() == 64 &&
             receipt.at("skillCallId").get<std::string>().size() == 32 &&
             receipt.at("ctxReceipts").size() == 1 &&
             receipt.at("ctxReceipts").at(0).at("op") == "knowledge.search",
         "the receipt names the call, the package and the ctx receipts");
  Expect(world.ctx_calls.size() == 1 && world.ctx_calls.at(0).first == "knowledge.search",
         "the controller runs knowledge operations itself");
  Expect(world.run_requests.size() == 2 && world.run_requests.at(1).at("journal").size() == 1 &&
             world.run_requests.at(1).at("journal").at(0).at("ok") == true,
         "the program runs again with the backend reply in the journal");
  Expect(result.completion_status == "completed" && result.content == "Two hits." &&
             result.final_finish_reason == "stop",
         "the final answer is the text of the last model call");
  Expect(result.continuation_messages.empty(),
         "a finished response has no hidden rounds for the client");
  const auto response = InteractionSessionPresenter{}.BuildResponseSpec(world.resolution, context, result);
  Expect(!response.payload.at("naim").contains("continuation_messages") &&
             response.payload.at("choices").at(0).at("message").at("content") == "Two hits.",
         "a finished response has no naim.continuation_messages");
  Expect(world.ctx_scopes.at(0).owner_kind == "user" &&
             world.ctx_scopes.at(0).selected_knowledge_ids.empty(),
         "the backend gets the owner scope of the call");
  std::cout << "ok: plane-tools-default-loop" << '\n';
}

void TestRoundLimit() {
  World world("round-limit");
  FakeModel model;
  model.replies = {
      ToolCalls(json::array({Call("read", "skill_read", {{"skillId", "kv-count"}})}))};
  auto context = Context(world, UserPayload("loop"));
  const auto result = model.Executor().Execute(world.resolution, context);
  Expect(model.requests.size() == 10, "eight plane rounds, one limited round and a stop");
  Expect(HasTool(model.requests.at(7), "skill_read") && !HasTool(model.requests.at(8), "skill_read") &&
             HasTool(model.requests.at(8), "weather"),
         "after eight rounds the model gets no plane tools");
  Expect(ToolResult(json::array({model.requests.at(9).at("messages").back()}), "read")
                 .at("error") == "plane_round_limit",
         "a plane call after the limit returns plane_round_limit");
  Expect(result.completion_status == "incomplete_due_to_limits" &&
             result.stop_reason == "plane_round_limit" &&
             !result.assistant_message.contains("tool_calls"),
         "a model that keeps calling plane tools stops without leaking calls");
  std::cout << "ok: plane-tools-round-limit" << '\n';
}

void TestMixedCalls() {
  World world("mixed");
  FakeModel model;
  model.replies = {ToolCalls(json::array(
      {Call("read-1", "skill_read", {{"skillId", "kv-count"}}), Call("weather-1", "weather", {})}))};
  auto context = Context(world, UserPayload("both"));
  const auto result = model.Executor().Execute(world.resolution, context);
  Expect(model.requests.size() == 1 && result.final_finish_reason == "tool_calls",
         "a client call returns to the client");
  Expect(result.assistant_message.at("tool_calls").size() == 1 &&
             result.assistant_message.at("tool_calls").at(0).at("id") == "weather-1",
         "the client gets only its own calls");
  const auto& continuation = result.continuation_messages;
  Expect(continuation.size() == 2 && continuation.at(0).at("tool_calls").size() == 2 &&
             continuation.at(1).at("tool_call_id") == "read-1",
         "the continuation has the message with all calls and the plane results");

  // The client adds the continuation and its own result, then the model answers.
  FakeModel next;
  next.replies = {Text("Sunny.")};
  auto payload = UserPayload("both");
  for (const auto& message : continuation) payload["messages"].push_back(message);
  payload["messages"].push_back({{"role", "tool"}, {"tool_call_id", "weather-1"}, {"content", "sun"}});
  auto next_context = Context(world, payload);
  const auto answer = next.Executor().Execute(world.resolution, next_context);
  Expect(answer.content == "Sunny." && next.requests.at(0).at("messages").size() == 4,
         "the next request continues with the hidden round");
  std::cout << "ok: plane-tools-mixed-calls" << '\n';
}

json NaimCtxArguments(const json& call) {
  return json::parse(call.at("function").at("arguments").get<std::string>());
}

void TestNaimCtx() {
  World world("naim-ctx");
  const std::vector<std::string> files{"files"};
  FakeModel model;
  model.replies = {ToolCalls(json::array(
      {Call("run-pdf", "skill_run", {{"skillId", "pdf-words"}, {"arguments", {{"query", "w"}}}})}))};
  auto context = Context(world, UserPayload("words"), files);
  auto first = model.Executor().Execute(world.resolution, context);
  const auto ctx_call = first.assistant_message.at("tool_calls").at(0);
  const auto ctx_arguments = NaimCtxArguments(ctx_call);
  Expect(model.requests.size() == 1 && ctx_call.at("id") == "run-pdf" &&
             ctx_call.at("function").at("name") == "naim_ctx" && ctx_arguments.at("seq") == 0 &&
             ctx_arguments.at("op") == "files.read_bytes" && ctx_arguments.at("effect") == "read" &&
             ctx_arguments.at("args").at("path") == "a.pdf",
         "a client operation goes to the client as naim_ctx in place of skill_run");
  const auto call_id = ctx_arguments.at("skillCallId").get<std::string>();
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  Expect(store.LoadSkillCall(call_id)->status == "suspended", "the call waits for the client");

  // The client answers seq 0. The program needs the client again.
  auto history = UserPayload("words");
  for (const auto& message : first.continuation_messages) history["messages"].push_back(message);
  history["messages"].push_back(
      {{"role", "tool"},
       {"tool_call_id", "run-pdf"},
       {"content", json{{"ok", true}, {"value", "aGVsbG8="},
                        {"receipt", {{"op", "files.read_bytes"}, {"status", "ok"}}}}
                       .dump()}});
  FakeModel second_model;
  second_model.replies = {Text("unused")};
  auto second_context = Context(world, history, files);
  auto second = second_model.Executor().Execute(world.resolution, second_context);
  const auto second_call = second.assistant_message.at("tool_calls").at(0);
  Expect(second_model.requests.empty() && NaimCtxArguments(second_call).at("seq") == 1 &&
             NaimCtxArguments(second_call).at("op") == "files.list" &&
             second.continuation_messages.size() == 1,
         "a resumed call that needs the client again does not call the model");
  const auto journal = json::parse(store.LoadSkillCall(call_id)->journal_json);
  Expect(journal.size() == 1 && journal.at(0).at("op") == "files.read_bytes" &&
             journal.at(0).at("args").at("path") == "a.pdf" &&
             journal.at(0).at("value") == "aGVsbG8=",
         "the journal takes the operation from the stored call and the value from the client");

  // A result for another operation is rejected.
  for (const auto& message : second.continuation_messages) history["messages"].push_back(message);
  auto wrong = history;
  auto wrong_arguments = NaimCtxArguments(second_call);
  wrong_arguments["seq"] = 0;
  wrong["messages"].back()["tool_calls"][0]["function"]["arguments"] = wrong_arguments.dump();
  wrong["messages"].push_back({{"role", "tool"}, {"tool_call_id", "run-pdf"}, {"content", "{}"}});
  InteractionRequestContext wrong_context;
  wrong_context.payload = wrong;
  std::optional<InteractionValidationError> error;
  Expect(world.Prepare(&wrong_context, &error) == nullptr && error &&
             error->code == "naim_ctx_seq_mismatch",
         "a naim_ctx result with a wrong seq is rejected");
  auto missing = history;
  InteractionRequestContext missing_context;
  missing_context.payload = missing;
  error.reset();
  Expect(world.Prepare(&missing_context, &error) == nullptr && error &&
             error->code == "naim_ctx_result_missing",
         "a naim_ctx call without a result is rejected");

  // The client answers seq 1. The call completes and the model sees only
  // skill_run with the final result.
  history["messages"].push_back(
      {{"role", "tool"},
       {"tool_call_id", "run-pdf"},
       {"content", json{{"ok", true}, {"value", json::array({"a.pdf"})}}.dump()}});
  FakeModel third_model;
  third_model.replies = {Text("Three words.")};
  auto third_context = Context(world, history, files);
  const auto third = third_model.Executor().Execute(world.resolution, third_context);
  Expect(third_model.requests.size() == 1 && third.content == "Three words.",
         "the model answers after the call completes");
  const auto& messages = third_model.requests.at(0).at("messages");
  Expect(messages.dump().find("naim_ctx") == std::string::npos, "the model never sees naim_ctx");
  Expect(messages.size() == 3 && messages.at(1).at("tool_calls").at(0).at("function").at("name") ==
                                     "skill_run",
         "the naim_ctx pairs become one skill_run call");
  const auto rewritten_arguments =
      json::parse(messages.at(1).at("tool_calls").at(0).at("function").at("arguments").get<std::string>());
  Expect(rewritten_arguments.at("skillId") == "pdf-words" &&
             rewritten_arguments.at("arguments").at("query") == "w",
         "the skill_run call has the stored arguments");
  const auto final_result = ToolResult(messages, "run-pdf");
  Expect(final_result.at("data").at("words") == 3 && final_result.at("data").at("first") == "aGVsbG8=" &&
             final_result.at("receipt").at("ctxReceipts").size() == 1,
         "the tool result is the final skill result");
  Expect(store.LoadSkillCall(call_id)->status == "completed", "the call is completed");
  std::cout << "ok: plane-tools-naim-ctx" << '\n';
}

void TestRunChecks() {
  World world("checks");
  FakeModel model;
  model.replies = {
      ToolCalls(json::array(
          {Call("pdf", "skill_run", {{"skillId", "pdf-words"}, {"arguments", json::object()}}),
           Call("ui", "skill_run", {{"skillId", "ui-skill"}, {"arguments", json::object()}}),
           Call("writer", "skill_run", {{"skillId", "writer"}, {"arguments", json::object()}}),
           Call("bad-args", "skill_run", {{"skillId", "kv-count"}, {"arguments", {{"query", 5}}}}),
           Call("old", "skill_run", {{"skillId", "kv-count"}, {"version", 7}, {"arguments", json::object()}}),
           Call("web", "skill_run", {{"skillId", "web-get"}, {"arguments", json::object()}})})),
      Text("done")};
  world.ctx_fails = true;
  auto context = Context(world, UserPayload("checks"));
  model.Executor().Execute(world.resolution, context);
  const auto& messages = model.requests.at(1).at("messages");
  Expect(ToolResult(messages, "pdf").at("error") == "client_capability_missing",
         "a files operation without the client capability fails the call");
  Expect(ToolResult(messages, "ui").at("error") == "client_capability_missing",
         "a device skill needs a declared client capability");
  Expect(ToolResult(messages, "writer").at("error") == "effect_not_allowed",
         "an effect that the binding does not allow is refused");
  Expect(ToolResult(messages, "bad-args").at("error") == "invalid_arguments",
         "arguments must match the input schema");
  Expect(ToolResult(messages, "old").at("error") == "skill_unavailable",
         "an unknown version is refused");
  const auto web = ToolResult(messages, "web");
  Expect(web.at("data").at("ok") == false && web.at("data").at("error") == "not_supported" &&
             web.at("receipt").at("ctxReceipts").at(0).at("op") == "http.get",
         "a backend task error goes to the program as the operation result");
  std::size_t ui_runs = 0;
  for (const auto& request : world.run_requests) {
    if (request.at("chain").back().at("skillId") == "ui-skill" ||
        request.at("chain").back().at("skillId") == "writer") {
      ++ui_runs;
    }
  }
  Expect(ui_runs == 0, "refused calls do not reach the runner");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  Expect(store.LoadSkillVersion("pdf-words", 1)->review_status == "approved",
         "a missing client capability does not revoke the version");
  std::cout << "ok: plane-tools-run-checks" << '\n';
}

void TestViolation() {
  World world("violation");
  FakeModel model;
  model.replies = {
      ToolCalls(json::array(
          {Call("bad", "skill_run", {{"skillId", "bad-skill"}, {"arguments", json::object()}}),
           Call("rogue", "skill_run", {{"skillId", "rogue"}, {"arguments", json::object()}}),
           Call("garbage", "skill_run", {{"skillId", "garbage"}, {"arguments", json::object()}})})),
      Text("The skill failed.")};
  auto context = Context(world, UserPayload("bad"));
  model.Executor().Execute(world.resolution, context);
  const auto result = ToolResult(model.requests.at(1).at("messages"), "bad");
  Expect(result.at("error") == "skill_revoked", "a violation returns skill_revoked");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  const auto version = store.LoadSkillVersion("bad-skill", 1);
  Expect(version->review_status == "revoked" &&
             version->review_reason.starts_with("executor: output_schema") &&
             store.LoadSkillsFactorySkill("bad-skill")->current_version == 0,
         "a violation revokes the version through SkillsFactory");
  Expect(store.LoadSkillVersion("kv-count", 1)->review_status == "approved" &&
             store.LoadSkillVersion("rogue", 1)->review_status == "revoked" &&
             store.LoadSkillVersion("rogue", 1)->review_reason ==
                 "executor: journal_mismatch: operation 0 (named source: kv-count version 1)",
         "a violation revokes only the called version; the named source is in the reason");
  const auto garbage = ToolResult(model.requests.at(1).at("messages"), "garbage");
  const auto garbage_call = store.LoadSkillCall(garbage.at("receipt").at("skillCallId"));
  Expect(garbage.at("error") == "runner_protocol" && garbage_call &&
             garbage_call->status == "failed",
         "invalid runner data fails the call and does not leave it running");
  std::cout << "ok: plane-tools-violation-revokes" << '\n';
}

void TestStream() {
  World world("stream");
  auto context = Context(world, UserPayload("stream"));
  const InteractionStreamSessionExecutor executor(
      [](const auto&, int) { return false; }, [](const auto&, const auto&) { return true; },
      [](const json& payload, const auto&, const auto&, bool, int) { return payload; });
  std::vector<json> requests;
  std::vector<std::pair<std::string, json>> events;
  ResolvedInteractionPolicy policy;
  const auto result = executor.Execute(
      "request-1", "session-1", "tools-plane", world.resolution, context, policy,
      [&](const json& payload, int) {
        requests.push_back(payload);
        StreamedInteractionSegmentResult segment;
        segment.model = "qwen";
        if (requests.size() == 1) {
          segment.assistant_message = ToolCalls(json::array(
              {Call("run-1", "skill_run", {{"skillId", "kv-count"}, {"arguments", json::object()}})}));
          segment.assistant_message["content"] = "Checking. ";
          segment.cleaned_text = "Checking. ";
          segment.summary.text = "Checking. ";
          segment.summary.finish_reason = "tool_calls";
        } else {
          segment.assistant_message = Text("Two.");
          segment.cleaned_text = "Two.";
          segment.summary.text = "Two.";
        }
        return segment;
      },
      [&](const std::string& name, const json& value) {
        events.emplace_back(name, value);
        return true;
      },
      [] { return true; });
  std::vector<json> progress;
  json complete;
  for (const auto& [name, value] : events) {
    if (name == "progress" && value.value("phase", "") == "skill_run") progress.push_back(value);
    if (name == "complete") complete = value;
  }
  Expect(requests.size() == 2 && result.content == "Checking. Two.",
         "the stream runs the plane round and keeps the streamed text");
  Expect(requests.at(1).at("messages").at(1).at("content") == "Checking. ",
         "the hidden round keeps the text of the model");
  Expect(progress.size() == 3 && progress.at(0).at("stage") == "started" &&
             progress.at(0).at("skillId") == "kv-count" && progress.at(0).at("version") == 1 &&
             progress.at(2).at("stage") == "Reading" && progress.at(2).at("percent") == 50 &&
             progress.at(0).at("request_id") == "request-1",
         "skill_run progress events: one per run start and one per program stage");
  Expect(!complete.at("naim").contains("continuation_messages") &&
             complete.at("message").at("content") == "Checking. Two." &&
             !complete.at("message").contains("tool_calls"),
         "a finished stream has no continuation, and its message has all streamed text");

  // The tool-call deltas of plane tools do not reach the client.
  const InteractionUpstreamEventParser parser;
  const InteractionTextPostProcessor text;
  const InteractionStreamSegmentExecutor segments(
      [](const auto&, auto, bool, const auto&, bool) { return std::string("{}"); },
      [](const auto&, const auto&, const auto&, const auto&) {
        InteractionStreamingUpstreamConnection stream;
        const std::string wire =
            "data: {\"model\":\"qwen\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
            "\"id\":\"a\",\"type\":\"function\",\"function\":{\"name\":\"skill_\"}}]}}]}\n\n"
            "data: {\"model\":\"qwen\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
            "\"function\":{\"name\":\"run\",\"arguments\":\"{}\"}}]}}]}\n\n"
            "data: {\"model\":\"qwen\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,"
            "\"id\":\"b\",\"type\":\"function\",\"function\":{\"name\":\"skill_search\","
            "\"arguments\":\"\"}}]}}]}\n\n"
            "data: {\"model\":\"qwen\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,"
            "\"function\":{\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        stream.read_next_chunk = [wire, delivered = false]() mutable {
          if (delivered) return std::string{};
          delivered = true;
          return wire;
        };
        stream.close = [] {};
        return stream;
      },
      [](const auto&, const auto&, const auto&, const auto&) {
        return InteractionUpstreamResponse{500, "", {}};
      },
      [text](std::string value) { return text.SanitizeInteractionText(std::move(value)); },
      [parser](const auto& payload) { return parser.ExtractInteractionUsage(payload); },
      [text](const auto& payload) { return text.ExtractInteractionText(payload); },
      [parser](const auto& payload) { return parser.ExtractInteractionFinishReason(payload); });
  std::vector<json> deltas;
  const auto segment = segments.Execute(
      world.resolution, context, policy, "session-1", "request-1", context.payload, 0,
      [](const std::string&, const std::string&) { return true; },
      [&](const std::string& name, const json& value) {
        if (name == "delta" && value.contains("tool_calls")) deltas.push_back(value.at("tool_calls"));
        return true;
      });
  Expect(segment.assistant_message.at("tool_calls").size() == 2,
         "the controller still gets every call");
  Expect(deltas.size() == 2 && deltas.at(0).at(0).at("index") == 0 &&
             deltas.at(1).at(0).at("index") == 0 &&
             json(deltas).dump().find("skill_run") == std::string::npos,
         "plane tool deltas are hidden and the visible calls are indexed without gaps");
  std::cout << "ok: plane-tools-stream" << '\n';
}

// A public-v1 model: each round answers the next scripted call.
InteractionSessionResult RunPublic(World& world, const InteractionRequestContext& context,
                                   const std::vector<json>& calls, std::vector<json>* payloads,
                                   std::vector<std::pair<std::string, json>>* events) {
  ResolvedInteractionPolicy policy;
  return ExecutePublicResponseWithRunner(
      world.resolution, context, policy,
      [&](const json& payload, int, const auto&) {
        payloads->push_back(payload);
        StreamedInteractionSegmentResult segment;
        segment.summary.finish_reason = "tool_calls";
        segment.assistant_message = ToolCalls(json::array({calls.at(payloads->size() - 1)}));
        return segment;
      },
      [&](const std::string& name, const json& value) {
        events->emplace_back(name, value);
        return true;
      });
}

void TestPublicResponse() {
  World world("public");
  world.resolution.desired_state.interaction->response_protocol = "public-v1";
  json payload{{"messages", json::array({{{"role", "user"}, {"content", "count"}}})},
               {"tools", json::array()}};
  {
    auto context = Context(world, payload);
    std::vector<json> payloads;
    std::vector<std::pair<std::string, json>> events;
    const auto result = RunPublic(
        world, context,
        {Call("run-1", "skill_run", {{"skillId", "kv-count"}, {"arguments", json::object()}}),
         Call("finish-1", "finish_response", {{"text", "Two hits."}, {"result", json::object()}})},
        &payloads, &events);
    Expect(result.completion_status == "completed" && result.content == "Two hits.",
           "public-v1 completes after a plane round");
    Expect(HasTool(payloads.at(0), "skill_run") && HasTool(payloads.at(0), "finish_response"),
           "public-v1 offers the plane tools with the response tools");
    Expect(!result.public_response.contains("continuation_messages") &&
               result.continuation_messages.empty(),
           "a finished public-v1 response has no continuation_messages");
    Expect(ToolResult(payloads.at(1).at("messages"), "run-1").at("data").at("hits") == 2,
           "the model gets the plane round");
    bool skill_progress = false;
    for (const auto& [name, value] : events) {
      if (name == "response.progress" && value.value("phase", "") == "skill_run") {
        skill_progress = true;
      }
    }
    Expect(skill_progress, "public-v1 sends response.progress with phase skill_run");
  }
  // A client operation: response.tool_required with naim_ctx.
  const std::vector<std::string> files{"files"};
  auto context = Context(world, payload, files);
  std::vector<json> payloads;
  std::vector<std::pair<std::string, json>> events;
  const auto first = RunPublic(
      world, context,
      {Call("run-pdf", "skill_run", {{"skillId", "pdf-words"}, {"arguments", json::object()}})},
      &payloads, &events);
  Expect(first.completion_status == "tool_required" && events.back().first == "response.tool_required",
         "a client operation ends with response.tool_required");
  const auto& message = first.public_response.at("message");
  Expect(message.at("tool_calls").at(0).at("function").at("name") == "naim_ctx" &&
             first.public_response.at("continuation_messages").back() == message,
         "the naim_ctx call replaces skill_run and ends the continuation");
  auto history = payload;
  for (const auto& item : first.public_response.at("continuation_messages")) {
    history["messages"].push_back(item);
  }
  history["messages"].push_back(
      {{"role", "tool"}, {"tool_call_id", "run-pdf"}, {"content", json{{"ok", true}, {"value", "eA=="}}.dump()}});
  payloads.clear();
  auto second_context = Context(world, history, files);
  const auto second = RunPublic(world, second_context, {}, &payloads, &events);
  Expect(payloads.empty() && second.completion_status == "tool_required" &&
             NaimCtxArguments(second.public_response.at("message").at("tool_calls").at(0)).at("seq") == 1,
         "public-v1 resumes the call and asks the client again");
  for (const auto& item : second.public_response.at("continuation_messages")) {
    history["messages"].push_back(item);
  }
  history["messages"].push_back(
      {{"role", "tool"}, {"tool_call_id", "run-pdf"}, {"content", json{{"ok", true}, {"value", json::array()}}.dump()}});
  auto third_context = Context(world, history, files);
  const auto third = RunPublic(
      world, third_context,
      {Call("finish-1", "finish_response", {{"text", "Three words."}, {"result", json::object()}})},
      &payloads, &events);
  Expect(third.completion_status == "completed" && payloads.size() == 1 &&
             payloads.at(0).at("messages").dump().find("naim_ctx") == std::string::npos &&
             ToolResult(payloads.at(0).at("messages"), "run-pdf").at("data").at("words") == 3,
         "public-v1 gives the model the final skill result");
  std::cout << "ok: plane-tools-public-v1" << '\n';
}

std::time_t ParseTime(const std::string& text) {
  std::tm parts{};
  std::istringstream input(text);
  input >> std::get_time(&parts, "%Y-%m-%d %H:%M:%S");
  return timegm(&parts);
}

void TestSkillCallStore() {
  World world("store");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  naim::SkillCallRecord old;
  old.id = std::string(32, 'a');
  old.plane_name = "tools-plane";
  old.tool_call_id = "call";
  old.skill_id = "kv-count";
  old.version = 1;
  old.status = "suspended";
  old.expires_at = "2000-01-01 00:00:00";
  store.InsertSkillCall(old);
  Expect(!store.LoadSkillCall(old.id), "an expired call is not loaded");
  auto fresh = old;
  fresh.id = std::string(32, 'b');
  fresh.expires_at.clear();
  store.InsertSkillCall(fresh);
  sqlite3* db = nullptr;
  sqlite3_open(world.db_path.c_str(), &db);
  sqlite3_stmt* statement = nullptr;
  sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM skill_calls", -1, &statement, nullptr);
  sqlite3_step(statement);
  const int rows = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(db);
  Expect(rows == 1, "an insert deletes the expired calls");
  const auto loaded = store.LoadSkillCall(fresh.id);
  Expect(loaded && loaded->expires_at > loaded->created_at, "a new call expires later");
  auto changed = *loaded;
  changed.status = "completed";
  changed.journal_json = R"([{"seq":0}])";
  Expect(!store.UpdateSkillCall(changed, "running"), "an update needs the expected status");
  Expect(store.UpdateSkillCall(changed, "suspended") &&
             store.LoadSkillCall(fresh.id)->status == "completed",
         "an update with the expected status writes the call");
  const auto finished = store.LoadSkillCall(fresh.id);
  const auto expiry = ParseTime(finished->expires_at) - ParseTime(finished->updated_at);
  Expect(finished->journal_json == "[]" && expiry > 29 * 86400 && expiry <= 30 * 86400,
         "a finished call drops its journal and is kept for 30 days");
  Expect(TruncateUtf8("абв", 3) == "а" && TruncateUtf8("абв", 4) == "аб" &&
             TruncateUtf8("ab", 5) == "ab",
         "UTF-8 text is cut at a character boundary");
  std::cout << "ok: plane-tools-skill-call-store" << '\n';
}

void TestBindingEffects() {
  World world("binding");
  const PlaneSkillCatalogService catalog(
      MakeMutationService(),
      [](const std::string&, const std::string&, const std::string& fallback) { return fallback; });
  auto item = catalog.BuildSkillPayload(world.db_path, "tools-plane", "kv-count");
  Expect(item.at("allowed_effects") == json::array({"read"}), "the default binding allows read");
  item = catalog.UpdateBinding(world.db_path, "tools-plane", "kv-count",
                               json{{"allowed_effects", {"write", "read", "write"}}},
                               world.root.string());
  Expect(item.at("allowed_effects") == json::array({"read", "write"}),
         "the binding stores unique sorted effects");
  bool rejected = false;
  try {
    catalog.UpdateBinding(world.db_path, "tools-plane", "kv-count",
                          json{{"allowed_effects", {"none"}}}, world.root.string());
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  Expect(rejected, "only read, write, network and device can be allowed");
  std::cout << "ok: plane-tools-binding-effects" << '\n';
}

void TestDeltaFilter() {
  PlaneToolDeltaFilter filter;
  const auto first = filter.Filter(json::array(
      {{{"index", 0}, {"function", {{"name", "naim"}}}},
       {{"index", 1}, {"function", {{"name", "weather"}, {"arguments", ""}}}}}));
  Expect(first.size() == 1 && first.at(0).at("index") == 0,
         "a client call is sent at once with the first visible index; a possible plane name waits");
  const auto second = filter.Filter(json::array({{{"index", 0}, {"function", {{"name", "_ctx"}}}}}));
  Expect(second.empty(), "a plane call is hidden");
  const auto third = filter.Filter(json::array(
      {{{"index", 0}, {"function", {{"arguments", "{}"}}}},
       {{"index", 1}, {"function", {{"arguments", "{}"}}}}}));
  Expect(third.size() == 1 && third.at(0).at("index") == 0,
         "later deltas follow the decision with the visible index");
  const auto late = filter.Filter(json::array({{{"index", 2}, {"function", {{"name", "skill_"}}}}}));
  Expect(late.empty(), "a name that can become a plane name waits");
  const auto flushed = filter.Flush();
  Expect(flushed.size() == 1 && flushed.at(0).at("index") == 1 &&
             flushed.at(0).at("function").at("name") == "skill_",
         "held client deltas are sent at the end of the stream");
  std::cout << "ok: plane-tools-delta-filter" << '\n';
}


void ExecSql(const std::string& db_path, const std::string& sql) {
  sqlite3* db = nullptr;
  sqlite3_open(db_path.c_str(), &db);
  char* message = nullptr;
  const int code = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message);
  const std::string text = message == nullptr ? "" : message;
  sqlite3_free(message);
  sqlite3_close(db);
  Expect(code == SQLITE_OK, "sql failed: " + text);
}

// Starts a pdf-words call that waits for the client and returns the history
// with the client answer to it.
json SuspendedHistory(World& world, const std::string& session, std::string* call_id) {
  FakeModel model;
  model.replies = {ToolCalls(json::array(
      {Call("run-pdf", "skill_run", {{"skillId", "pdf-words"}, {"arguments", {{"query", "w"}}}})}))};
  auto context = Context(world, UserPayload("words"), {"files"}, "user", session);
  const auto first = model.Executor().Execute(world.resolution, context);
  *call_id = NaimCtxArguments(first.assistant_message.at("tool_calls").at(0))
                 .at("skillCallId")
                 .get<std::string>();
  auto history = UserPayload("words");
  for (const auto& message : first.continuation_messages) history["messages"].push_back(message);
  history["messages"].push_back(
      {{"role", "tool"}, {"tool_call_id", "run-pdf"},
       {"content", json{{"ok", true}, {"value", "aGk="}}.dump()}});
  return history;
}

void TestOwnerBindingAndExpiry() {
  World world("owner");
  std::string call_id;
  const auto history = SuspendedHistory(world, "s1", &call_id);
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  const auto expect_expired = [&](const InteractionSessionResult& result, const FakeModel& model,
                                  const std::string& message) {
    Expect(model.requests.size() == 1 && result.content == "ok", message + ": the model runs");
    const auto& messages = model.requests.at(0).at("messages");
    const auto call = messages.at(1).at("tool_calls").at(0);
    Expect(messages.dump().find("naim_ctx") == std::string::npos &&
               call.at("function").at("name") == "skill_run" &&
               json::parse(call.at("function").at("arguments").get<std::string>()) ==
                   json{{"skillCallId", call_id}} &&
               ToolResult(messages, "run-pdf").at("error") == "skill_call_expired",
           message + ": the pair becomes an expired skill_run call");
  };
  for (const auto& [owner, session] :
       std::vector<std::pair<std::string, std::optional<std::string>>>{
           {"service_account:other", "s1"}, {"user", "s2"}, {"user", std::nullopt}}) {
    FakeModel model;
    model.replies = {Text("ok")};
    auto context = Context(world, history, {"files"}, owner, session);
    const auto result = model.Executor().Execute(world.resolution, context);
    expect_expired(result, model, "another owner or session");
    Expect(store.LoadSkillCall(call_id)->status == "suspended",
           "a foreign request does not resume the call");
  }
  // A missing client result of an unknown call is added.
  auto unanswered = history;
  unanswered["messages"].erase(unanswered["messages"].end() - 1);
  {
    FakeModel model;
    model.replies = {Text("ok")};
    auto context = Context(world, unanswered, {"files"}, "service_account:other", "s1");
    const auto result = model.Executor().Execute(world.resolution, context);
    expect_expired(result, model, "an unanswered unknown call");
    Expect(model.requests.at(0).at("messages").size() == 3, "one result is added");
  }
  // A running call of the owner gives 409; an old one is marked failed.
  ExecSql(world.db_path, "UPDATE skill_calls SET status = 'running' WHERE id = '" + call_id + "'");
  {
    FakeModel model;
    model.replies = {Text("ok")};
    auto context = Context(world, history, {"files"}, "user", "s1");
    bool conflict = false;
    try {
      model.Executor().Execute(world.resolution, context);
    } catch (const InteractionUpstreamHttpError& error) {
      conflict = error.status_code() == 409 && error.code() == "skill_call_running";
    }
    Expect(conflict && model.requests.empty(), "a running call of another request gives 409");
  }
  ExecSql(world.db_path, "UPDATE skill_calls SET updated_at = '2000-01-01 00:00:00' WHERE id = '" +
                             call_id + "'");
  {
    FakeModel model;
    model.replies = {Text("ok")};
    auto context = Context(world, history, {"files"}, "user", "s1");
    model.Executor().Execute(world.resolution, context);
    Expect(store.LoadSkillCall(call_id)->status == "failed" &&
               ToolResult(model.requests.at(0).at("messages"), "run-pdf").at("error") ==
                   "skill_call_interrupted",
           "a stale running call fails and the model gets its result");
  }
  // A deleted call row: the history keeps the pair as an expired call.
  ExecSql(world.db_path, "DELETE FROM skill_calls");
  {
    FakeModel model;
    model.replies = {Text("ok")};
    auto context = Context(world, history, {"files"}, "user", "s1");
    const auto result = model.Executor().Execute(world.resolution, context);
    expect_expired(result, model, "an expired call");
  }
  std::cout << "ok: plane-tools-owner-binding-and-expiry" << '\n';
}

void TestStoredKnowledgeScope() {
  World world("scope");
  FakeModel model;
  model.replies = {ToolCalls(json::array(
      {Call("run-mixed", "skill_run", {{"skillId", "mixed"}, {"arguments", json::object()}})}))};
  auto payload = UserPayload("mixed");
  payload["knowledge_scope_id"] = "company-a";
  auto context = Context(world, payload, {"files"});
  const auto first = model.Executor().Execute(world.resolution, context);
  auto history = UserPayload("mixed");
  history["knowledge_scope_id"] = "company-b";
  for (const auto& message : first.continuation_messages) history["messages"].push_back(message);
  history["messages"].push_back({{"role", "tool"}, {"tool_call_id", "run-mixed"},
                                 {"content", json{{"ok", true}, {"value", "eA=="}}.dump()}});
  FakeModel next;
  next.replies = {Text("done")};
  auto next_context = Context(world, history, {"files"});
  next.Executor().Execute(world.resolution, next_context);
  Expect(world.ctx_scopes.size() == 1 && world.ctx_scopes.at(0).knowledge_scope_id == "company-a" &&
             world.ctx_scopes.at(0).owner_kind == "user",
         "a resumed call uses the knowledge scope that it started with");
  Expect(world.ctx_scopes.at(0).skill_id == "mixed" && world.ctx_scopes.at(0).skill_version == 1 &&
             world.ctx_scopes.at(0).root_skill_id == "mixed" &&
             world.ctx_scopes.at(0).effects == std::vector<std::string>{"read"},
         "the ctx scope names the called version, its root skill and its allowed effects");
  Expect(ToolResult(next.requests.at(0).at("messages"), "run-mixed").at("data").at("hits") == 2,
         "the call completes after the knowledge operation");

  // The controller backends: no knowledge.put without the effect write, no
  // dot-only block ids, no http.get without browsing.
  auto scope = world.ctx_scopes.at(0);
  scope.desired_state.knowledge = naim::KnowledgeSettings{};
  scope.desired_state.knowledge->enabled = true;
  const auto backends = DefaultPlaneToolsBackends();
  const auto error_of = [&](const std::string& op, const json& args) {
    try {
      backends.ctx(scope, op, args, 1000);
    } catch (const PlaneCtxError& error) {
      return std::string(error.what());
    }
    return std::string("no error");
  };
  Expect(error_of("knowledge.put", {{"key", "k"}, {"value", json::object()}}) ==
             "effect_not_allowed",
         "knowledge.put needs the effect write");
  Expect(error_of("knowledge.read", {{"blockId", ".."}}) == "invalid_block_id",
         "a dot-only block id is rejected");
  Expect(error_of("http.get", {{"url", "https://example.com"}}) == "not_supported",
         "http.get needs WebGateway browsing");
  Expect(backends.revoke == nullptr, "the caller sets the revocation");
  std::cout << "ok: plane-tools-stored-knowledge-scope" << '\n';
}

void TestRootSkillOfChain() {
  World world("root");
  const auto factory = MakeFactory();
  auto child = ProgramVersion("Skill", {"read"});
  child["extends"] = {{"skillId", "kv-count"}, {"version", 1}};
  factory.CreateVersion(world.db_path, "mixed", child);
  factory.ApproveVersion(world.db_path, "mixed", 2);
  FakeModel model;
  model.replies = {ToolCalls(json::array(
      {Call("run-mixed", "skill_run", {{"skillId", "mixed"}, {"arguments", json::object()}})}))};
  auto context = Context(world, UserPayload("mixed"), {"files"});
  const auto first = model.Executor().Execute(world.resolution, context);
  Expect(world.run_requests.at(0).at("chain").size() == 2, "the call runs the chain");
  auto history = UserPayload("mixed");
  for (const auto& message : first.continuation_messages) history["messages"].push_back(message);
  history["messages"].push_back({{"role", "tool"}, {"tool_call_id", "run-mixed"},
                                 {"content", json{{"ok", true}, {"value", "eA=="}}.dump()}});
  FakeModel next;
  next.replies = {Text("done")};
  auto next_context = Context(world, history, {"files"});
  next.Executor().Execute(world.resolution, next_context);
  Expect(!world.ctx_scopes.empty() && world.ctx_scopes.at(0).skill_id == "mixed" &&
             world.ctx_scopes.at(0).skill_version == 2 &&
             world.ctx_scopes.at(0).root_skill_id == "kv-count",
         "the data namespace of a child skill is the root skill of its chain");
  std::cout << "ok: plane-tools-root-skill-of-chain" << '\n';
}

// A Knowledge Vault service in this process for the controller backends.
struct FakeVault {
  explicit FakeVault(const fs::path& path) : store(path.string()) { store.Open(); }

  HttpResponse Send(const PlaneToolsScope& scope, const std::string& method,
                    const std::string& path, const json& body) {
    {
      const std::lock_guard lock(mutex);
      requests.push_back(method + " " + path);
    }
    if (fail_transport) throw std::runtime_error("no route to the vault");
    HttpResponse response;
    const auto respond = [&](int status, const json& value) {
      response.status_code = status;
      response.body = value.dump();
      return response;
    };
    if (fail_writes && method == "POST" && path == "/v1/blocks") {
      return respond(503, {{"status", "unavailable"}});
    }
    // The runtime admits the owner scope that the controller names.
    std::vector<std::string> admitted;
    if (!scope.owner_scope.empty()) admitted.push_back(scope.owner_scope);
    const std::string blocks = "/v1/blocks/";
    if (method == "POST" && path == "/v1/blocks") {
      const auto result = store.WriteBlock(body);
      return respond(result.value("status", std::string{}) == "version_conflict" ? 409 : 201,
                     result);
    }
    if (method == "POST" && path == "/v1/blocks/purge-batch") {
      return respond(200, store.PurgeBlocks(body));
    }
    if (method == "POST" && path == "/v1/blocks/purge-prefix") {
      return respond(200, store.PurgeBlocksByPrefix(body));
    }
    if (method == "POST" && path == "/v1/search") return respond(200, store.Search(body));
    if (path.starts_with(blocks) && (method == "GET" || method == "DELETE")) {
      const auto id = path.substr(blocks.size());
      const auto result =
          method == "GET" ? store.ReadBlock(id, admitted) : store.DeleteBlock(id, body);
      return respond(result.contains("error") ? 404 : 200, result);
    }
    return respond(404, {{"status", "not_found"}});
  }

  naim::knowledge_runtime::KnowledgeStore store;
  std::mutex mutex;
  std::vector<std::string> requests;
  std::atomic<bool> fail_writes = false;
  std::atomic<bool> fail_transport = false;
};

std::int64_t CountSkillDataRows(const std::string& db_path, const std::string& where = "1") {
  sqlite3* db = nullptr;
  sqlite3_open(db_path.c_str(), &db);
  sqlite3_stmt* statement = nullptr;
  sqlite3_prepare_v2(db, ("SELECT COUNT(*) FROM skill_data_keys WHERE " + where).c_str(), -1,
                     &statement, nullptr);
  sqlite3_step(statement);
  const auto count = sqlite3_column_int64(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(db);
  return count;
}

void TestSkillData() {
  World world("skill-data");
  FakeVault vault(world.root / "vault");
  const auto backends = DefaultPlaneToolsBackends(
      [&](const PlaneToolsScope& scope, const std::string& method, const std::string& path,
          const json& body, int timeout_ms) {
        Expect(scope.desired_state.knowledge && timeout_ms > 0,
               "the vault request has the plane knowledge and a timeout");
        return vault.Send(scope, method, path, body);
      });
  const auto secret = KnowledgeOwnerIdentity::Secret(world.db_path);
  const auto user_scope = KnowledgeOwnerIdentity::OwnerScope(secret, "tools-plane", "user", 7);
  PlaneToolsScope user;
  user.db_path = world.db_path;
  user.desired_state = world.resolution.desired_state;
  user.desired_state.knowledge = naim::KnowledgeSettings{};
  user.desired_state.knowledge->enabled = true;
  user.owner_kind = "user";
  user.owner_user_id = 7;
  user.skill_id = "notes-writer";
  user.skill_version = 3;
  user.root_skill_id = "notes-root";
  user.effects = {"read", "write"};
  auto other = user;
  other.owner_user_id = 8;
  auto anonymous = user;
  anonymous.owner_kind = "anonymous";
  anonymous.owner_user_id.reset();
  const auto call = [&](const PlaneToolsScope& scope, const std::string& op, const json& args) {
    return backends.ctx(scope, op, args, 5000);
  };
  const auto error_of = [&](const PlaneToolsScope& scope, const std::string& op,
                            const json& args) {
    try {
      call(scope, op, args);
    } catch (const PlaneCtxError& error) {
      return std::string(error.what());
    }
    return std::string("no error");
  };

  // put and get; an identical put changes nothing.
  const json value{{"city", "Рига"}, {"count", 3}};
  const auto put = call(user, "knowledge.put", {{"key", "prefs"}, {"value", value}});
  const auto block_id = put.value.at("blockId").get<std::string>();
  Expect(put.value.at("created") == true &&
             block_id == KnowledgeOwnerIdentity::SkillDataBlockId(secret, "tools-plane", "user:7",
                                                                  "notes-root", "prefs") &&
             block_id.starts_with(KnowledgeOwnerIdentity::SkillDataPlanePrefix(secret,
                                                                               "tools-plane")) &&
             block_id.find(naim::ComputeSha256Hex("prefs").substr(0, 32)) == std::string::npos &&
             !put.value.at("versionId").get<std::string>().empty(),
         "put derives the block id with the controller secret from the plane, the owner, the "
         "root skill and the key");
  Expect(user_scope.starts_with("owner:") &&
             user_scope != "owner:" + naim::ComputeSha256Hex("tools-plane\nuser:7") &&
             user_scope != KnowledgeOwnerIdentity::OwnerScope("another-secret", "tools-plane",
                                                              "user", 7),
         "the owner scope needs the controller secret");
  Expect(put.receipt.at("op") == "knowledge.put" && put.receipt.at("blockId") == block_id &&
             put.receipt.at("versionId") == put.value.at("versionId") &&
             put.receipt.at("bytes") == value.dump().size() && put.receipt.contains("at"),
         "the put receipt names the block, the version and the bytes");
  const auto stored = vault.store.ReadBlock(block_id).at("block");
  Expect(stored.at("type") == "skill_data" && stored.at("owner_plane_id") == "tools-plane" &&
             stored.at("scope_ids") == json::array({user_scope}) &&
             stored.at("created_by") == "skill:notes-writer@3" &&
             stored.at("title") == "prefs" && stored.at("body") == value.dump() &&
             stored.at("payload").at("rootSkillId") == "notes-root" &&
             stored.at("payload").at("skillId") == "notes-writer" &&
             stored.at("payload").at("version") == 3 &&
             !stored.at("payload").contains("expires_at_epoch_ms"),
         "the block has the owner scope, the type skill_data and the payload of the key");
  const auto got = call(user, "knowledge.get", {{"key", "prefs"}});
  Expect(got.value.at("value") == value && got.value.at("blockId") == block_id &&
             got.value.at("versionId") == put.value.at("versionId") &&
             got.value.at("title") == "prefs" && !got.value.at("updatedAt").get<std::string>().empty(),
         "get returns the value of the key");
  const auto again = call(user, "knowledge.put", {{"key", "prefs"}, {"value", value}});
  Expect(again.value.at("created") == false &&
             again.value.at("versionId") == put.value.at("versionId"),
         "an identical put keeps the version");

  // Versions: a stale expected version is a conflict.
  Expect(error_of(user, "knowledge.put",
                  {{"key", "prefs"}, {"value", 1}, {"expectedVersionId", "v-stale"}}) ==
             "version_conflict",
         "a stale expected version is a version conflict");
  const auto updated = call(user, "knowledge.put",
                            {{"key", "prefs"},
                             {"value", "текст"},
                             {"title", "Заметка"},
                             {"expectedVersionId", put.value.at("versionId")}});
  Expect(updated.value.at("created") == false &&
             updated.value.at("versionId") != put.value.at("versionId") &&
             vault.store.ReadBlock(block_id).at("block").at("body") == "текст" &&
             call(user, "knowledge.get", {{"key", "prefs"}}).value.at("title") == "Заметка",
         "a put with the current version writes a new version; a text value is the body");
  Expect(error_of(user, "knowledge.put", {{"key", "fresh"}, {"value", 1},
                                          {"expectedVersionId", ""}}) == "no error" &&
             error_of(user, "knowledge.put", {{"key", "fresh"}, {"value", 1},
                                              {"expectedVersionId", ""}}) == "version_conflict",
         "an empty expected version creates a key only once");
  Expect(CountSkillDataRows(world.db_path, "key_sha256 = '" + naim::ComputeSha256Hex("fresh") +
                                               "'") == 1,
         "a refused write of an existing key keeps its row");
  Expect(error_of(user, "knowledge.put",
                  {{"key", "stale-new"}, {"value", 1}, {"expectedVersionId", "v-x"}}) ==
                 "version_conflict" &&
             CountSkillDataRows(world.db_path, "key_sha256 = '" +
                                                   naim::ComputeSha256Hex("stale-new") + "'") == 0,
         "a refused write of a new key gives its place back");

  // Replay: the same operation returns its first result and writes nothing.
  auto replay = user;
  replay.operation_id = "0123456789abcdef0123456789abcdef:4";
  const auto first_put = call(replay, "knowledge.put", {{"key", "replayed"}, {"value", "first"}});
  const auto replayed = call(replay, "knowledge.put",
                             {{"key", "replayed"},
                              {"value", "second"},
                              {"expectedVersionId", "v-stale"},
                              {"expiresInSeconds", 600}});
  Expect(replayed.value == first_put.value && first_put.value.at("created") == true &&
             call(user, "knowledge.get", {{"key", "replayed"}}).value.at("value") == "first",
         "a replayed put returns the first result without a write");
  auto next_operation = replay;
  next_operation.operation_id = "0123456789abcdef0123456789abcdef:5";
  Expect(call(next_operation, "knowledge.put", {{"key", "replayed"}, {"value", "second"}})
                 .value.at("created") == false &&
             call(user, "knowledge.get", {{"key", "replayed"}}).value.at("value") == "second",
         "another operation writes the key");

  // Owners: another user, an anonymous client, another root skill.
  Expect(call(other, "knowledge.get", {{"key", "prefs"}}).value.is_null(),
         "another owner does not get the key");
  const auto foreign = call(other, "knowledge.put", {{"key", "prefs"}, {"value", "theirs"}});
  Expect(foreign.value.at("created") == true && foreign.value.at("blockId") != block_id &&
             call(user, "knowledge.get", {{"key", "prefs"}}).value.at("value") == "текст",
         "another owner writes its own key");
  Expect(error_of(anonymous, "knowledge.put", {{"key", "prefs"}, {"value", 1}}) ==
                 "owner_required" &&
             error_of(anonymous, "knowledge.get", {{"key", "prefs"}}) == "owner_required",
         "an anonymous client has no skill data");
  auto secured = user;
  secured.owner_kind = "secured_connection:0123456789abcdef01234567";
  secured.owner_user_id.reset();
  Expect(error_of(secured, "knowledge.put", {{"key", "prefs"}, {"value", 1}}) ==
                 "owner_required" &&
             error_of(secured, "knowledge.delete", {{"key", "prefs"}}) == "owner_required" &&
             call(secured, "knowledge.get", {{"key", "prefs"}}).value.is_null(),
         "a secured connection cannot write skill data: its key changes each session");
  auto other_root = user;
  other_root.root_skill_id = "other-root";
  Expect(call(other_root, "knowledge.get", {{"key", "prefs"}}).value.is_null(),
         "another root skill does not get the key");
  auto child = user;
  child.skill_id = "notes-child";
  child.skill_version = 1;
  Expect(call(child, "knowledge.get", {{"key", "prefs"}}).value.at("value") == "текст",
         "a child skill of the root shares the data");
  auto subject = user;
  subject.owner_kind = "external_subject:sa-1:hash-1";
  subject.owner_user_id.reset();
  const auto subject_put = call(subject, "knowledge.put", {{"key", "prefs"}, {"value", "s"}});
  Expect(vault.store.ReadBlock(subject_put.value.at("blockId")).at("block").at("scope_ids") ==
             json::array({"external_subject:sa-1:hash-1"}),
         "the data of an external subject has the subject scope");

  // Search and read: only the owner finds its data.
  const auto found = [&](const PlaneToolsScope& scope, const std::string& id) {
    for (const auto& item : call(scope, "knowledge.search", {{"query", "текст"}}).value) {
      if (item.at("blockId") == id) return true;
    }
    return false;
  };
  Expect(found(user, block_id) && !found(other, block_id) && !found(anonymous, block_id),
         "only the owner search finds the skill data");
  Expect(error_of(user, "knowledge.read", {{"blockId", block_id}}) == "no error" &&
             error_of(other, "knowledge.read", {{"blockId", block_id}}) == "not_found" &&
             error_of(anonymous, "knowledge.read", {{"blockId", block_id}}) == "not_found",
         "only the owner reads the skill data block");
  auto company = user;
  company.knowledge_scope_id = "company-a";
  Expect(found(company, block_id) &&
             error_of(company, "knowledge.read", {{"blockId", block_id}}) == "no error",
         "a company-scoped call of the owner finds its data");
  auto selecting = user;
  selecting.selected_knowledge_ids = {"some-other-knowledge"};
  Expect(error_of(selecting, "knowledge.read", {{"blockId", block_id}}) == "no error",
         "read accepts a plane block when the plane selects other knowledge");

  // Effects and arguments.
  auto reader = user;
  reader.effects = {"read"};
  auto none = user;
  none.effects.clear();
  Expect(error_of(reader, "knowledge.put", {{"key", "k"}, {"value", 1}}) == "effect_not_allowed" &&
             error_of(reader, "knowledge.delete", {{"key", "k"}}) == "effect_not_allowed" &&
             error_of(reader, "knowledge.get", {{"key", "k"}}) == "no error" &&
             error_of(none, "knowledge.get", {{"key", "k"}}) == "effect_not_allowed",
         "put and delete need write, get needs read");
  Expect(error_of(user, "knowledge.put", {{"key", ""}, {"value", 1}}) == "invalid_key" &&
             error_of(user, "knowledge.put", {{"key", std::string(129, 'k')}, {"value", 1}}) ==
                 "invalid_key" &&
             error_of(user, "knowledge.put", {{"key", "a\nb"}, {"value", 1}}) == "invalid_key" &&
             error_of(user, "knowledge.get", {{"key", 5}}) == "invalid_key" &&
             error_of(user, "knowledge.put", {{"key", std::string(128, 'k')}, {"value", 1}}) ==
                 "no error",
         "a key has 1 to 128 bytes without control characters");
  Expect(error_of(user, "knowledge.put", {{"key", "big"}, {"value", std::string(65535, 'x')}}) ==
                 "value_too_large" &&
             error_of(user, "knowledge.put",
                      {{"key", "big"}, {"value", std::string(65534, 'x')}}) == "no error",
         "a value has at most 64 KiB of JSON");
  std::string long_title;
  for (int i = 0; i < 201; ++i) long_title += "я";
  Expect(error_of(user, "knowledge.put", {{"key", "t"}, {"value", 1}, {"title", long_title}}) ==
                 "invalid_arguments" &&
             error_of(user, "knowledge.put",
                      {{"key", "t"}, {"value", 1}, {"title", long_title.substr(2)}}) ==
                 "no error" &&
             error_of(user, "knowledge.put", {{"key", "t"}}) == "invalid_arguments" &&
             error_of(user, "knowledge.put",
                      {{"key", "t"}, {"value", 1}, {"expiresInSeconds", 59}}) ==
                 "invalid_arguments" &&
             error_of(user, "knowledge.put",
                      {{"key", "t"}, {"value", 1}, {"expiresInSeconds", 31536001}}) ==
                 "invalid_arguments" &&
             error_of(user, "knowledge.put",
                      {{"key", "t"}, {"value", 1}, {"expectedVersionId", 5}}) ==
                 "invalid_arguments",
         "title, value, expiry and expected version are checked");

  // Expiry: an expired key is absent and the next put deletes it.
  const auto expiring =
      call(user, "knowledge.put", {{"key", "soon"}, {"value", "x"}, {"expiresInSeconds", 60}});
  const auto expiring_id = expiring.value.at("blockId").get<std::string>();
  auto expiring_block = vault.store.ReadBlock(expiring_id).at("block");
  Expect(expiring_block.at("payload").at("expires_at_epoch_ms").get<std::int64_t>() > 0 &&
             call(user, "knowledge.get", {{"key", "soon"}}).value.at("value") == "x",
         "a key with an expiry is present before it expires");
  expiring_block["payload"]["expires_at_epoch_ms"] = 1;
  expiring_block["version_id"] = "v-expired";
  vault.store.WriteBlock(expiring_block);
  ExecSql(world.db_path, "UPDATE skill_data_keys SET expires_at = 1 WHERE block_id = '" +
                             expiring_id + "'");
  Expect(call(user, "knowledge.get", {{"key", "soon"}}).value.is_null() &&
             error_of(user, "knowledge.read", {{"blockId", expiring_id}}) == "not_found",
         "an expired key is absent");
  call(user, "knowledge.put", {{"key", "later"}, {"value", 1}});
  Expect(vault.store.ReadBlock(expiring_id).contains("error") &&
             CountSkillDataRows(world.db_path, "block_id = '" + expiring_id + "'") == 0,
         "the next put of the namespace purges the expired key and its block");

  // delete, and the same put after a delete.
  call(user, "knowledge.put", {{"key", "prefs"}, {"value", "текст"}});
  Expect(call(user, "knowledge.delete", {{"key", "prefs"}}).value == json{{"deleted", true}} &&
             call(user, "knowledge.get", {{"key", "prefs"}}).value.is_null() &&
             call(user, "knowledge.delete", {{"key", "prefs"}}).value == json{{"deleted", false}},
         "delete removes the key once");
  Expect(vault.store.ReadBlock(block_id).contains("error") &&
             vault.store.Search({{"plane_id", "tools-plane"}, {"query", "текст"},
                                 {"owner_scope", user_scope}})
                     .dump()
                     .find(block_id) == std::string::npos,
         "a deleted value is purged: no block and no deletion record keep it");
  Expect(call(user, "knowledge.put", {{"key", "prefs"}, {"value", "текст"}}).value.at("created") ==
                 true &&
             call(user, "knowledge.get", {{"key", "prefs"}}).value.at("value") == "текст",
         "a deleted key can be written again with the same value");
  Expect(vault.store.ReadBlock(block_id).contains("block") &&
             !vault.store.ReadBlock(block_id).contains("status"),
         "the block of the key is current again");

  // A failed transport is knowledge_unavailable; a new key keeps its place.
  vault.fail_transport = true;
  Expect(error_of(user, "knowledge.put", {{"key", "offline"}, {"value", 1}}) ==
                 "knowledge_unavailable" &&
             error_of(user, "knowledge.get", {{"key", "offline"}}) == "knowledge_unavailable" &&
             error_of(user, "knowledge.delete", {{"key", "offline"}}) == "knowledge_unavailable" &&
             CountSkillDataRows(world.db_path, "key_sha256 = '" +
                                                   naim::ComputeSha256Hex("offline") + "'") == 1,
         "a failed transport is a task error");
  vault.fail_transport = false;
  call(user, "knowledge.delete", {{"key", "offline"}});

  // A write with an unknown outcome keeps the place of a new key.
  vault.fail_writes = true;
  Expect(error_of(user, "knowledge.put", {{"key", "lost"}, {"value", 1}}) ==
                 "knowledge_unavailable" &&
             CountSkillDataRows(world.db_path, "key_sha256 = '" +
                                                   naim::ComputeSha256Hex("lost") + "'") == 1,
         "a failed write keeps the place of the key");
  vault.fail_writes = false;
  call(user, "knowledge.delete", {{"key", "lost"}});

  // Quota: 1000 live keys per namespace; expired keys do not count.
  const std::string user_owner = "user:7";
  const auto live = CountSkillDataRows(
      world.db_path, "owner_key = '" + user_owner + "' AND root_skill_id = 'notes-root'");
  std::string rows;
  for (std::int64_t i = 0; i < kMaxSkillDataKeys - 1 - live; ++i) {
    rows += std::string(rows.empty() ? "" : ",") + "('tools-plane','" + user_owner +
            "','notes-root','fake-" + std::to_string(i) + "','fake-block-" + std::to_string(i) +
            "',1,0,CURRENT_TIMESTAMP)";
  }
  ExecSql(world.db_path, "INSERT INTO skill_data_keys(plane_name, owner_key, root_skill_id, "
                         "key_sha256, block_id, bytes, expires_at, updated_at) VALUES " +
                             rows);
  // Two new keys at once for the last place: one of them gets it.
  std::vector<std::string> results(2);
  std::vector<std::thread> threads;
  for (int i = 0; i < 2; ++i) {
    threads.emplace_back([&, i] {
      results[static_cast<std::size_t>(i)] =
          error_of(user, "knowledge.put", {{"key", "race-" + std::to_string(i)}, {"value", i}});
    });
  }
  for (auto& thread : threads) thread.join();
  std::sort(results.begin(), results.end());
  Expect(results == std::vector<std::string>{"no error", "quota_exceeded"},
         "two new keys for the last place: one is written, one gets quota_exceeded");
  Expect(error_of(user, "knowledge.put", {{"key", "prefs"}, {"value", "changed"}}) ==
                 "no error" &&
             error_of(other, "knowledge.put", {{"key", "own"}, {"value", 1}}) == "no error" &&
             error_of(other_root, "knowledge.put", {{"key", "own"}, {"value", 1}}) == "no error",
         "a full namespace still updates its keys and does not limit other namespaces");
  ExecSql(world.db_path, "UPDATE skill_data_keys SET expires_at = 1 WHERE key_sha256 = 'fake-0'");
  Expect(error_of(user, "knowledge.put", {{"key", "after-expiry"}, {"value", 1}}) == "no error" &&
             CountSkillDataRows(world.db_path, "key_sha256 = 'fake-0'") == 0,
         "an expired key gives its place to a new key");

  // The plane delete purges the skill data blocks of the plane; rows go
  // with the plane.
  vault.store.WriteBlock({{"block_id", "plain-note"}, {"knowledge_id", "plain-note"},
                          {"plane_id", "tools-plane"}, {"body", "plain"}});
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  auto with_knowledge = *store.LoadDesiredState("tools-plane");
  with_knowledge.knowledge = naim::KnowledgeSettings{};
  with_knowledge.knowledge->enabled = true;
  store.ReplaceDesiredState(with_knowledge, 2);
  PurgePlaneSkillData(world.db_path, "tools-plane",
                      [&](const PlaneToolsScope& scope, const std::string& method,
                          const std::string& path, const json& body, int) {
                        return vault.Send(scope, method, path, body);
                      });
  Expect(vault.store.ReadBlock(block_id).contains("error") &&
             vault.store.ReadBlock(subject_put.value.at("blockId")).contains("error") &&
             vault.store.ReadBlock("plain-note").contains("block"),
         "the plane purge removes only the skill data blocks of the plane");
  store.DeletePlane("tools-plane");
  Expect(CountSkillDataRows(world.db_path) == 0, "the skill data rows are deleted with the plane");
  std::cout << "ok: plane-tools-skill-data" << '\n';
}

void TestSkillDataQuotaAcrossConnections() {
  World world("skill-data-quota");
  for (int round = 0; round < 10; ++round) {
    const auto root = "root-" + std::to_string(round);
    std::string rows;
    for (int i = 0; i < kMaxSkillDataKeys - 1; ++i) {
      rows += std::string(rows.empty() ? "" : ",") + "('tools-plane','user:1','" + root +
              "','key-" + std::to_string(i) + "','block-" + std::to_string(i) +
              "',1,0,CURRENT_TIMESTAMP)";
    }
    ExecSql(world.db_path, "INSERT INTO skill_data_keys(plane_name, owner_key, root_skill_id, "
                           "key_sha256, block_id, bytes, expires_at, updated_at) VALUES " +
                               rows);
    // Two store connections without the lock of the backends.
    std::atomic<int> written = 0;
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; ++i) {
      threads.emplace_back([&, i] {
        naim::ControllerStore store(world.db_path);
        store.Initialize();
        naim::SkillDataKeyRecord row;
        row.plane_name = "tools-plane";
        row.owner_key = "user:1";
        row.root_skill_id = root;
        row.key_sha256 = "race-" + std::to_string(i);
        row.block_id = "race-block-" + std::to_string(i);
        if (store.UpsertSkillDataKey(row, 1, kMaxSkillDataKeys)) ++written;
      });
    }
    for (auto& thread : threads) thread.join();
    Expect(written == 1 && CountSkillDataRows(world.db_path, "root_skill_id = '" + root + "'") ==
                               kMaxSkillDataKeys,
           "two connections never take more than the quota");
  }
  std::cout << "ok: plane-tools-skill-data-quota-across-connections" << '\n';
}

void TestRunnerBusy() {
  World world("busy");
  FakeModel model;
  model.replies = {ToolCalls(json::array(
                       {Call("busy-1", "skill_run", {{"skillId", "busy-skill"}, {"arguments", json::object()}})})),
                   Text("done")};
  world.busy_left = 2;
  auto context = Context(world, UserPayload("busy"));
  model.Executor().Execute(world.resolution, context);
  Expect(world.run_requests.size() == 3 &&
             ToolResult(model.requests.at(1).at("messages"), "busy-1").at("status") == "ok",
         "a busy runner gets the request again");
  World busy("busy-forever");
  busy.busy_forever = true;
  FakeModel stuck;
  stuck.replies = model.replies;
  auto stuck_context = Context(busy, UserPayload("busy"));
  const auto started = std::chrono::steady_clock::now();
  stuck.Executor().Execute(busy.resolution, stuck_context);
  const auto waited = std::chrono::steady_clock::now() - started;
  Expect(ToolResult(stuck.requests.at(1).at("messages"), "busy-1").at("error") == "runner_busy" &&
             waited >= std::chrono::milliseconds(1000) && waited < std::chrono::seconds(5),
         "a runner that stays busy fails the call at its time limit");
  std::cout << "ok: plane-tools-runner-busy" << '\n';
}

void TestRevokeThroughUpstream() {
  httplib::Server server;
  json received;
  std::string path;
  server.Post(R"(/api/v1/skills-factory/.*)", [&](const httplib::Request& request,
                                                  httplib::Response& response) {
    path = request.path;
    received = json::parse(request.body);
    response.set_content(R"({"status":"revoked"})", "application/json");
  });
  const int port = server.bind_to_any_port("127.0.0.1");
  std::thread thread([&] { server.listen_after_bind(); });
  server.wait_until_ready();
  World world("upstream");
  const SkillsFactoryHttpService upstream(RequestSupport(), MakeFactory(),
                                          "http://127.0.0.1:" + std::to_string(port));
  upstream.RevokeVersion(world.db_path, "kv-count", 1, "executor: output_schema");
  server.stop();
  thread.join();
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  Expect(path == "/api/v1/skills-factory/kv-count/versions/1/revoke" &&
             received == json{{"reason", "executor: output_schema"}} &&
             store.LoadSkillVersion("kv-count", 1)->review_status == "approved",
         "with an upstream the revocation goes to the upstream SkillsFactory");
  std::cout << "ok: plane-tools-revoke-through-upstream" << '\n';
}

void TestPersistOnlyUnfinished() {
  World world("persist");
  const auto persist = [&](const std::string& session, const InteractionSessionResult& result) {
    InteractionRequestContext context;
    context.request_id = "request-1";
    context.persist_conversation = true;
    context.conversation_session_id = session;
    context.owner_kind = "user";
    context.delta_messages = json::array({{{"role", "user"}, {"content", "hi"}}});
    context.payload = {{"messages", context.delta_messages}};
    const auto error =
        InteractionConversationService().PersistResponse(world.db_path, world.resolution, &context, result);
    Expect(!error, "the response is stored");
    naim::ControllerStore store(world.db_path);
    store.Initialize();
    return store.LoadInteractionMessages(session);
  };
  InteractionSessionResult unfinished;
  unfinished.segments.emplace_back();
  unfinished.final_finish_reason = "tool_calls";
  unfinished.assistant_message = ToolCalls(json::array({Call("w", "weather", {})}));
  unfinished.continuation_messages =
      json::array({ToolCalls(json::array({Call("r", "skill_read", {{"skillId", "kv-count"}}),
                                          Call("w", "weather", {})})),
                   {{"role", "tool"}, {"tool_call_id", "r"}, {"content", "{}"}}});
  const auto stored = persist("persist-unfinished", unfinished);
  Expect(stored.size() == 3 && stored.at(1).role == "assistant" && stored.at(2).role == "tool",
         "an unfinished response stores the hidden rounds");
  InteractionSessionResult finished;
  finished.segments.emplace_back();
  finished.assistant_message = Text("Done.");
  const auto final_only = persist("persist-finished", finished);
  Expect(final_only.size() == 2 &&
             json::parse(final_only.at(1).content_json).at("content") == "Done.",
         "a finished response stores only the final message");
  std::cout << "ok: plane-tools-persist-only-unfinished" << '\n';
}

void TestPublicProgressScanThisTurn() {
  World world("public-scan");
  world.resolution.desired_state.interaction->response_protocol = "public-v1";
  world.resolution.desired_state.interaction->action_explanations_enabled = true;
  const json action{{"kind", "action_explanation"}, {"summary", "Reading the company."}};
  json payload{
      {"messages",
       json::array({{{"role", "user"}, {"content", "old"}},
                    ToolCalls(json::array({Call("old-progress", "report_progress", action)})),
                    {{"role", "tool"}, {"tool_call_id", "old-progress"}, {"content", "{}"}},
                    {{"role", "user"}, {"content", "new"}}})},
      {"tools", json::array({{{"type", "function"},
                              {"function", {{"name", "read_company"},
                                            {"parameters", {{"type", "object"}}}}}}})}};
  InteractionRequestContext context;
  context.request_id = "request-1";
  context.payload = payload;
  std::vector<json> payloads;
  std::vector<std::pair<std::string, json>> events;
  RunPublic(world, context,
            {Call("read-1", "read_company", json::object()),
             Call("progress-1", "report_progress", action),
             Call("read-2", "read_company", json::object())},
            &payloads, &events);
  Expect(payloads.size() >= 2 &&
             payloads.at(1).at("tool_choice").at("function").at("name") == "report_progress",
         "an action explanation of an earlier turn does not count");
  std::cout << "ok: plane-tools-public-progress-scan" << '\n';
}

}  // namespace

int plane_tools_service_tests() {
  TestAvailability();
  TestRequestValidation();
  TestDefaultLoop();
  TestRoundLimit();
  TestMixedCalls();
  TestNaimCtx();
  TestRunChecks();
  TestViolation();
  TestStream();
  TestPublicResponse();
  TestSkillCallStore();
  TestBindingEffects();
  TestDeltaFilter();
  TestOwnerBindingAndExpiry();
  TestStoredKnowledgeScope();
  TestRootSkillOfChain();
  TestSkillData();
  TestSkillDataQuotaAcrossConnections();
  TestRunnerBusy();
  TestRevokeThroughUpstream();
  TestPersistOnlyUnfinished();
  TestPublicProgressScanThisTurn();
  return 0;
}
