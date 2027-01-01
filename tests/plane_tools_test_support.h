#pragma once

// The test plane of the plane tools suites: approved program skills, fake
// backends, a fake model and helpers. Only test sources include it.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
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

#include "default_settings.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/api/skills/skills_factory_http_service.h"
#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/control/interaction/interaction_public_response.h"
#include "naim/control/interaction/interaction_service.h"
#include "naim/control/interaction/interaction_text_post_processor.h"
#include "naim/control/interaction/interaction_upstream_event_parser.h"
#include "naim/control/knowledge/knowledge_owner_identity.h"
#include "naim/control/plane/plane_mutation_service.h"
#include "naim/control/skills/plane_skill_catalog_service.h"
#include "naim/control/skills/plane_tools_service.h"
#include "naim/control/skills/skill_authoring_service.h"
#include "naim/control/skills/skills_factory_service.h"
#include "naim/runtime/knowledge/knowledge_store.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

namespace plane_tools_test {

namespace fs = std::filesystem;
using nlohmann::json;
using namespace naim::controller;

inline void Expect(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

inline constexpr const char* kUsage =
    "## Когда применять\nСчитает данные по запросу.\n## Аргументы\nquery.\n"
    "## Результат\nИтог.\n## Ограничения\nНет.\n";

inline std::string Base64(const std::string& text) {
  return naim::EncodeBytesBase64(std::vector<unsigned char>(text.begin(), text.end()));
}

inline json ProgramVersion(const std::string& class_name, const std::vector<std::string>& effects,
                    const json& limits = json::object(),
                    const std::vector<std::string>& ctx_groups = {"files"}) {
  return json{
      {"limits", limits},
      {"ctxGroups", ctx_groups},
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

inline PlaneMutationService MakeMutationService() {
  PlaneMutationService::Deps deps;
  deps.apply_desired_state = [](std::ostream&, const std::string& db_path,
                                const naim::DesiredState& state, const std::string&,
                                const std::string&, std::optional<int>) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.ReplaceDesiredState(state);
    return 0;
  };
  deps.make_plane_service = [](const std::string&) -> PlaneService {
    throw std::runtime_error("plane service is not used in plane tools tests");
  };
  deps.enable_runtime_sync_after_apply = false;
  return PlaneMutationService(std::move(deps), naim::test::kDefaultSettings.control.node_names);
}

// `review_planes` gets the plane of each review with the runner of a plane.
inline SkillsFactoryService MakeFactory(SkillRunnerCall runner = nullptr,
                                        std::vector<std::string>* review_planes = nullptr) {
  if (!runner) {
    runner = [](const std::string& action, const json&) {
      return action == "check" ? json{{"passed", true}, {"problems", json::array()}}
                               : json{{"passed", true}, {"total", 1}, {"failed", 0},
                                      {"skipped", 0}, {"report", "ok"}};
    };
  }
  auto plane_runner = [runner, review_planes](const std::string&, const std::string& plane) {
    if (review_planes != nullptr) review_planes->push_back(plane);
    return runner;
  };
  return SkillsFactoryService(
      MakeMutationService(),
      [](const std::string&, const std::string&, const std::string& fallback) { return fallback; },
      naim::test::kDefaultSettings.control.node_names, runner, std::move(plane_runner));
}

inline const ControllerRequestSupport& RequestSupport() {
  static const ControllerRequestSupport support;
  return support;
}

inline const std::vector<std::string> kPlaneSkills{"kv-count", "pdf-words", "web-get", "bad-skill",
                                            "ui-skill", "writer",    "notes",   "rogue",
                                            "garbage",  "mixed",     "busy-skill"};

// The seeded store roots of World, one for each variant of `programs` and
// `authoring`. Each World copies a seeded root: the seed runs 33
// SkillsFactory operations, and each operation opens the RocksDB store of
// the skills. With a new seed for each World, plane_tools_service_tests took
// 104 s of its 120 s CTest limit on the ARM64 release runner.
struct SeededWorldRoots {
  ~SeededWorldRoots() {
    for (const auto& [variant, root] : roots) {
      std::error_code error;
      fs::remove_all(root, error);
    }
  }
  std::mutex mutex;
  std::map<std::pair<bool, bool>, fs::path> roots;
};

// A plane with approved program skills and fake backends. With `authoring`
// the stored plane lets the model create skills and the backends reach a
// local SkillsFactory and the plane catalog.
struct World {
  explicit World(const std::string& name, bool programs = true, bool authoring = false) {
    root = UniqueRoot(name);
    fs::copy(SeededRoot(programs, authoring), root, fs::copy_options::recursive);
    db_path = (root / "controller.sqlite").string();
    resolution.db_path = db_path;
    resolution.desired_state = PlaneState(programs, authoring);
    if (!resolution.desired_state.interaction) {
      resolution.desired_state.interaction = naim::InteractionSettings{};
    }
    // An answer budget that holds a package: a response can draft skills.
    if (!resolution.desired_state.interaction->completion_policy) {
      resolution.desired_state.interaction->completion_policy =
          naim::InteractionSettings::CompletionPolicy{"normal", 512, std::nullopt, 0, 16384,
                                                      30000, std::nullopt};
    }
    resolution.status_payload = {{"plane_name", "tools-plane"},
                                 {"served_model_name", "qwen"},
                                 {"active_model_id", "qwen"}};
    resolution.target = ControllerEndpointTarget{};
    resolution.target->raw = "http://127.0.0.1:8080";
    resolution.target->host = "127.0.0.1";
    resolution.target->port = 8080;
    SetBackends(authoring);
  }

  static fs::path UniqueRoot(const std::string& name) {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    return fs::temp_directory_path() / ("plane-tools-" + name + "-" + std::to_string(suffix));
  }

  // The plane as the store keeps it in generation 1.
  static naim::DesiredState StoredPlaneState() {
    json value{
        {"version", 2},
        {"plane_name", "tools-plane"},
        {"plane_mode", "llm"},
        {"model",
         {{"source", {{"type", "local"}, {"path", "/models/qwen"}}},
          {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
          {"served_model_name", "qwen"}}},
        {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
        {"infer", {{"replicas", 1}}},
        {"skills", {{"enabled", true}, {"factory_skill_ids", kPlaneSkills}}},
        {"app", {{"enabled", false}}},
    };
    naim::DesiredStateV2Validator::ValidateOrThrow(value);
    return naim::DesiredStateV2Renderer::Render(value);
  }

  static naim::DesiredState PlaneState(bool programs, bool authoring) {
    auto state = StoredPlaneState();
    state.skills->programs_enabled = programs;
    state.skills->model_authoring_enabled = authoring;
    return state;
  }

  // Seeds the root of the variant once in a process and returns it.
  static fs::path SeededRoot(bool programs, bool authoring) {
    static SeededWorldRoots seeded;
    std::lock_guard guard(seeded.mutex);
    auto& seeded_root = seeded.roots[{programs, authoring}];
    if (seeded_root.empty()) {
      const auto seed_root = UniqueRoot("seed");
      Seed(seed_root, programs, authoring);
      seeded_root = seed_root;
    }
    return seeded_root;
  }

  // The approved skills, the plane and its skill bindings. All stores close
  // before the return, so a copy of the root is a complete store.
  static void Seed(const fs::path& seed_root, bool programs, bool authoring) {
    fs::create_directories(seed_root);
    const auto seed_db = (seed_root / "controller.sqlite").string();
    naim::ControllerStore store(seed_db);
    store.Initialize();
    const auto factory = MakeFactory();
    // Each skill: its effects and its ctx groups.
    const std::vector<std::tuple<std::string, std::vector<std::string>, std::vector<std::string>>>
        programs_list{{"kv-count", {"read"}, {"knowledge"}},
                      {"pdf-words", {"read"}, {"files"}},
                      {"web-get", {"network"}, {"http"}},
                      {"bad-skill", {"read"}, {}},
                      {"ui-skill", {"device"}, {"ui"}},
                      {"writer", {"write"}, {"files"}},
                      {"rogue", {"read"}, {}},
                      {"garbage", {"read"}, {}},
                      {"mixed", {"read"}, {"files", "knowledge"}},
                      {"busy-skill", {"read"}, {}}};
    for (const auto& [id, effects, groups] : programs_list) {
      factory.CreateSkill(seed_db, json{{"id", id}, {"name", id + " name"}});
      auto version = ProgramVersion("Skill", effects,
                                    id == "busy-skill" ? json{{"timeout_ms", 1500}}
                                                       : json::object(),
                                    groups);
      // A program with ctx.http declares the public GET URLs that it reads.
      if (id == "web-get") {
        version["egress"] = json::array({{{"method", "GET"},
                                          {"url", "https://example.com/{page}"},
                                          {"args", {{"page", {{"maxChars", 40}}}}}}});
      }
      factory.CreateVersion(seed_db, id, version);
      factory.ApproveVersion(seed_db, id, 1);
    }
    factory.CreateSkill(seed_db, json{{"id", "notes"}, {"name", "notes"}});
    factory.CreateVersion(seed_db, "notes", json{{"kind", "instructions"}, {"usage", "Notes."}});
    factory.ApproveVersion(seed_db, "notes", 1);

    store.ReplaceDesiredState(StoredPlaneState(), 1);
    if (authoring) store.ReplaceDesiredState(PlaneState(programs, authoring), 2);
    for (const auto& [id, effects] :
         std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"web-get", {"network", "read"}}, {"ui-skill", {"device"}}}) {
      auto binding = *store.LoadPlaneSkillBinding("tools-plane", id);
      binding.allowed_effects = effects;
      store.UpsertPlaneSkillBinding(binding);
    }
  }

  // The fake skill runner and ctx backends; with `authoring` also the
  // SkillsFactory and the plane catalog of the World root.
  void SetBackends(bool authoring) {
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
    if (!authoring) return;
    backends.factory = [this](const std::string& db, const std::string& method,
                              const std::string& path, const json& body) {
      naim::HttpRequest request;
      request.method = method;
      request.path = path;
      if (!body.is_null()) request.body = body.dump();
      const auto response = *authoring_factory.HandleRequest(db, root.string(), naim::controller::RoutedRequest(request));
      factory_requests.push_back({method, path, body});
      return PlaneToolsFactoryReply{response.status_code, json::parse(response.body)};
    };
    backends.attach = [this](const std::string& db, const std::string& plane,
                             const std::string& skill_id, const std::vector<std::string>& effects) {
      PlaneSkillCatalogService(
          MakeMutationService(),
          [](const std::string&, const std::string&, const std::string& fallback) {
            return fallback;
          })
          .AttachSkill(db, plane, skill_id, root.string(), effects);
    };
  }

  // The fake skill runner of SkillsFactory reviews: the checks fail while
  // `checks_fail` is set, the tests fail `tests_fail` more times.
  json Review(const std::string& action, const json&) {
    if (action == "check") {
      if (checks_fail) {
        return json{{"passed", false},
                    {"problems", json::array({{{"check", "imports"}, {"path", "skill.py"},
                                               {"line", 1}, {"message", "os is not allowed"}}})}};
      }
      return json{{"passed", true}, {"problems", json::array()}};
    }
    if (!test_violation.empty()) {
      return json{{"passed", false}, {"total", 0}, {"failed", 0}, {"skipped", 0},
                  {"report", ""}, {"error", ""}, {"violation", test_violation}};
    }
    if (tests_fail > 0) {
      --tests_fail;
      return json{{"passed", false}, {"total", 2}, {"failed", 1}, {"skipped", 0},
                  {"report", "FAIL: test_total"}};
    }
    return json{{"passed", true}, {"total", 2}, {"failed", 0}, {"skipped", 0}, {"report", "ok"}};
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
    if (skill.starts_with("made-")) return completed({{"made", true}});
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

  // The versions that models do not use.
  std::vector<naim::SkillModelBlockRecord> Blocks() const {
    naim::ControllerStore store(db_path);
    store.Initialize();
    return store.LoadSkillModelBlocks(std::nullopt);
  }

  fs::path root;
  std::string db_path;
  PlaneInteractionResolution resolution;
  PlaneToolsBackends backends;
  std::vector<json> run_requests;
  std::vector<std::pair<std::string, json>> ctx_calls;
  std::vector<PlaneToolsScope> ctx_scopes;
  bool ctx_fails = false;
  int busy_left = 0;
  bool busy_forever = false;
  bool checks_fail = false;
  int tests_fail = 0;
  // The test run of a review reports this violation when it is set.
  std::string test_violation;
  std::vector<std::tuple<std::string, std::string, json>> factory_requests;
  // The planes whose skill runner reviewed a draft of the model.
  std::vector<std::string> review_planes;
  SkillsFactoryHttpService authoring_factory{
      RequestSupport(),
      MakeFactory([this](const std::string& action, const json& body) { return Review(action, body); },
                  &review_planes)};
};

inline json Call(const std::string& id, const std::string& name, const json& arguments) {
  return json{{"id", id},
              {"type", "function"},
              {"function", {{"name", name}, {"arguments", arguments.dump()}}}};
}

inline json ToolCalls(const json& calls) {
  return json{{"role", "assistant"}, {"content", nullptr}, {"tool_calls", calls}};
}

inline json Text(const std::string& text) { return json{{"role", "assistant"}, {"content", text}}; }

inline json UserPayload(const std::string& text) {
  return json{{"messages", json::array({{{"role", "user"}, {"content", text}}})},
              {"tools", json::array({{{"type", "function"},
                                      {"function", {{"name", "weather"},
                                                    {"parameters", {{"type", "object"}}}}}}})}};
}

inline bool HasTool(const json& payload, const std::string& name) {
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
  // The structured output flag of each request.
  std::vector<bool> structured;

  InteractionSessionExecutor Executor() {
    const InteractionUpstreamEventParser parser;
    const InteractionTextPostProcessor text;
    return InteractionSessionExecutor(
        [this](const auto&, json payload, bool, const auto&, bool structured_output) {
          requests.push_back(payload);
          structured.push_back(structured_output);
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
          InteractionUpstreamResponse upstream{200, response.dump(), {}};
          if (requests.back().value("context_mode", json{}) == "provided_only") {
            upstream.headers.emplace("x-naim-context-mode", "provided_only");
          }
          return upstream;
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

inline InteractionRequestContext Context(World& world, json payload,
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

inline json ToolResult(const json& messages, const std::string& tool_call_id) {
  for (const auto& message : messages) {
    if (message.value("role", "") == "tool" && message.value("tool_call_id", "") == tool_call_id) {
      return json::parse(message.at("content").get<std::string>());
    }
  }
  throw std::runtime_error("no tool result for " + tool_call_id);
}

// A public-v1 model: each round answers the next scripted call.
inline InteractionSessionResult RunPublic(World& world, const InteractionRequestContext& context,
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

}  // namespace plane_tools_test
