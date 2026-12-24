// Tests of the client executor: naim_ctx.executor, the placement rule, the
// naim_skill_exec hand-off and its answer, the package and ctx routes and
// the skill-runs route.

#include <iostream>
#include <algorithm>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/api/skills/plane_skill_call_http_service.h"
#include "naim/control/interaction/interaction_completion_policy_support.h"
#include "naim/control/interaction/interaction_payload_builder.h"
#include "naim/control/interaction/provided_context_policy.h"
#include "naim/control/skills/plane_skills_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/skill_record_codec.h"

#include "plane_tools_test_support.h"

using naim::HttpRequest;

namespace {

using namespace plane_tools_test;

// The validation error of a Prepare that has no history to check.
std::optional<InteractionValidationError> ignored;

NaimCtxExecutor Executor(std::int64_t max_package_bytes = 4 * 1024 * 1024) {
  return NaimCtxExecutor{"python-3.13", "naim-skill-libs-2026.11", "seatbelt", max_package_bytes};
}

json ExecutorJson() {
  return json{{"runtime", "python-3.13"},
              {"libs", "naim-skill-libs-2026.11"},
              {"sandbox", "seatbelt"},
              {"maxPackageBytes", 4194304}};
}

InteractionRequestContext DeviceContext(World& world, json payload,
                                        std::vector<std::string> capabilities = {"files"},
                                        std::optional<NaimCtxExecutor> executor = Executor(),
                                        const std::string& owner_kind = "user",
                                        std::optional<std::string> session_id = std::nullopt) {
  InteractionRequestContext context;
  context.request_id = "request-1";
  context.payload = std::move(payload);
  context.naim_ctx_capabilities = std::move(capabilities);
  context.naim_ctx_executor = std::move(executor);
  context.owner_kind = owner_kind;
  context.requested_session_id = std::move(session_id);
  std::optional<InteractionValidationError> error;
  context.plane_tools = world.Prepare(&context, &error);
  if (error) throw std::runtime_error("unexpected plane tools error " + error->code);
  return context;
}

json Arguments(const json& call) {
  return json::parse(call.at("function").at("arguments").get<std::string>());
}

// Runs one skill_run call; returns the round of the plane tools loop.
PlaneToolsLoop::Round Run(InteractionRequestContext& context, const std::string& skill_id,
                          const std::string& id = "run-dev") {
  PlaneToolsLoop loop(context.plane_tools, {});
  return loop.Execute(ToolCalls(json::array(
      {Call(id, "skill_run", {{"skillId", skill_id}, {"arguments", {{"query", "x"}}}})})));
}

json Entry(int seq, const std::string& op, const json& args, json receipt = nullptr) {
  return json{{"seq", seq},       {"op", op},           {"group", op.substr(0, op.find('.'))},
              {"argsSha256", naim::ComputeSha256Hex(args.dump())},
              {"ok", true},       {"error", ""},        {"valueBytes", 3},
              {"valueSha256", ""}, {"receipt", receipt}};
}

json Answer(json journal = json::array(), json data = {{"count", 1}},
            const std::string& status = "completed") {
  return json{{"status", status},
              {"result",
               {{"status", "ok"}, {"data", data}, {"message", ""}, {"evidence", json::array()}}},
              {"error", ""},
              {"violation", ""},
              {"violationSource", nullptr},
              {"durationMs", 640},
              {"journal", journal},
              {"executor",
               {{"os", "macos"}, {"sandbox", "seatbelt"}, {"python", "3.13.15"},
                {"libs", "naim-skill-libs-2026.11"}}}};
}

// Sends the answer of a naim_skill_exec call in the next request. Returns the
// final skill_run result, or {"client": message} when the client must answer
// again.
json Finish(World& world, const json& client_message, const json& answer,
            const std::string& owner_kind = "user",
            std::optional<std::string> session_id = std::nullopt) {
  auto history = UserPayload("count");
  history["messages"].push_back(client_message);
  const auto id = client_message.at("tool_calls").at(0).at("id").get<std::string>();
  history["messages"].push_back(
      {{"role", "tool"}, {"tool_call_id", id}, {"content", answer.dump()}});
  auto context = DeviceContext(world, history, {"files"}, Executor(), owner_kind,
                               std::move(session_id));
  PlaneToolsLoop loop(context.plane_tools, {});
  auto payload = context.payload;
  if (const auto client = loop.Begin(&payload)) return json{{"client", *client}};
  return ToolResult(payload.at("messages"), id);
}

naim::SkillCallRecord StoredCall(World& world, const json& client_message) {
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  return *store.LoadSkillCall(
      Arguments(client_message.at("tool_calls").at(0)).at("skillCallId").get<std::string>());
}

void TestExecutorParse() {
  World world("executor-parse");
  const InteractionRequestValidator validator;
  auto payload = UserPayload("hi");
  payload["naim_ctx"] = {{"capabilities", {"files", "devices"}}, {"executor", ExecutorJson()}};
  InteractionRequestContext context;
  Expect(!validator.ValidateAndNormalizeRequest(world.resolution, payload, &context) &&
             context.naim_ctx_executor && context.naim_ctx_executor->sandbox == "seatbelt" &&
             context.naim_ctx_executor->max_package_bytes == 4194304,
         "a valid executor is read");
  auto unknown = ExecutorJson();
  unknown["runtime"] = "python-3.14";
  payload["naim_ctx"]["executor"] = unknown;
  InteractionRequestContext other;
  Expect(!validator.ValidateAndNormalizeRequest(world.resolution, payload, &other) &&
             other.naim_ctx_executor->runtime == "python-3.14",
         "an unknown runtime is not an error");
  for (const auto& [key, value] :
       std::vector<std::pair<std::string, json>>{{"maxPackageBytes", "4194304"},
                                                 {"maxPackageBytes", 1024},
                                                 {"maxPackageBytes", 65 * 1024 * 1024},
                                                 {"sandbox", "docker"},
                                                 {"extra", true},
                                                 {"runtime", 3}}) {
    auto wrong = ExecutorJson();
    wrong[key] = value;
    payload["naim_ctx"]["executor"] = wrong;
    InteractionRequestContext rejected;
    const auto error = validator.ValidateAndNormalizeRequest(world.resolution, payload, &rejected);
    Expect(error && error->code == "malformed_request" &&
               error->details.at("field") == "naim_ctx.executor",
           "a wrong executor shape is malformed: " + key);
  }
  payload["naim_ctx"] = {{"capabilities", {"files"}}, {"executors", ExecutorJson()}};
  InteractionRequestContext rejected;
  Expect(validator.ValidateAndNormalizeRequest(world.resolution, payload, &rejected)->code ==
             "malformed_request",
         "naim_ctx keys are exact");
  std::cout << "ok: skill-exec-executor-parse" << '\n';
}

void TestPlacement() {
  World world("placement");
  // No device group: the plane runs the program.
  auto context = DeviceContext(world, UserPayload("count"));
  auto round = Run(context, "kv-count");
  Expect(round.step == PlaneToolsLoop::Step::kContinue && world.run_requests.size() == 2,
         "a skill without device groups runs in the plane");
  // A device group that the client does not declare.
  context = DeviceContext(world, UserPayload("count"), {"devices"});
  round = Run(context, "pdf-words");
  Expect(ToolResult(round.results, "run-dev").at("error") == "client_capability_missing",
         "a device group needs the client capability");
  // A matching executor: the device runs the program.
  const auto runs = world.run_requests.size();
  context = DeviceContext(world, UserPayload("count"));
  round = Run(context, "pdf-words");
  const auto& call = round.client_message.at("tool_calls").at(0);
  Expect(round.step == PlaneToolsLoop::Step::kClient &&
             call.at("function").at("name") == "naim_skill_exec" && call.at("id") == "run-dev" &&
             world.run_requests.size() == runs,
         "a matching executor gets naim_skill_exec and the plane runner does not run");
  const auto stored = StoredCall(world, round.client_message);
  Expect(stored.placement == "device" && stored.status == "suspended",
         "the call stores placement device");
  // Mixed groups go to the device too.
  context = DeviceContext(world, UserPayload("count"));
  Expect(Run(context, "mixed").client_message.at("tool_calls").at(0).at("function").at("name") ==
             "naim_skill_exec",
         "a skill with device and plane groups runs on the device");
  // No executor, other libraries or a too large chain: plane with naim_ctx.
  for (const auto& executor :
       std::vector<std::optional<NaimCtxExecutor>>{
           std::nullopt,
           NaimCtxExecutor{"python-3.13", "naim-skill-libs-2027.01", "seatbelt", 4194304},
           NaimCtxExecutor{"python-3.12", "naim-skill-libs-2026.11", "seatbelt", 4194304},
           Executor(16)}) {
    context = DeviceContext(world, UserPayload("count"), {"files"}, executor);
    round = Run(context, "pdf-words");
    Expect(round.client_message.at("tool_calls").at(0).at("function").at("name") == "naim_ctx",
           "without a matching executor the plane runs the program with naim_ctx");
  }
  // A version without ctxGroups is not admitted.
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  auto version = *store.LoadSkillVersion("kv-count", 1);
  json encoded = naim::EncodeSkillVersion(version);
  encoded.erase("ctx_groups");
  const auto old = naim::DecodeSkillVersion(encoded);
  Expect(!old.ctx_groups && !naim::EncodeSkillVersion(old).contains("ctx_groups") &&
             naim::DecodeSkillVersion(naim::EncodeSkillVersion(version)).ctx_groups ==
                 version.ctx_groups,
         "the codec keeps ctx_groups and a version without it");
  std::cout << "ok: skill-exec-placement" << '\n';
}

void TestHandOffAndPackage() {
  World world("hand-off");
  auto context = DeviceContext(world, UserPayload("count"));
  const auto round = Run(context, "mixed");
  const auto arguments = Arguments(round.client_message.at("tool_calls").at(0));
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  const auto version = *store.LoadSkillVersion("mixed", 1);
  const auto blob = *store.LoadSkillPackage(version.package_sha256);
  const auto& item = arguments.at("chain").at(0);
  Expect(arguments.at("skillCallId").get<std::string>().size() == 32 &&
             arguments.at("skillId") == "mixed" && arguments.at("version") == 1 &&
             arguments.at("packageSha256") == version.package_sha256 &&
             arguments.at("arguments") == json{{"query", "x"}} &&
             arguments.at("inputSchema").at("type") == "object" &&
             arguments.at("outputSchema").at("type") == "object" &&
             arguments.at("limits").at("ctx_calls") == 50 &&
             arguments.at("runtime") == "python-3.13" &&
             arguments.at("libs") == "naim-skill-libs-2026.11" &&
             arguments.at("expiresAt").get<std::string>().ends_with("Z"),
         "naim_skill_exec carries the call, the schemas, the limits and the expiry");
  Expect(item.at("ctxGroups") == json::array({"files", "knowledge"}) &&
             item.at("packageSha256") == version.package_sha256 &&
             item.at("packageBytes") == blob.content.size() &&
             item.at("entrypoint") == "skill:Skill" &&
             !item.contains("files") && !item.contains("directory"),
         "a chain item names its package without its files");
  const auto call_id = arguments.at("skillCallId").get<std::string>();
  const auto package = LoadSkillCallPackage(*context.plane_tools, call_id, version.package_sha256);
  Expect(package.status_code == 200 && package.raw && *package.raw == blob.content &&
             naim::ComputeSha256Hex(*package.raw) == version.package_sha256,
         "the package route returns the canonical blob of its hash");
  Expect(LoadSkillCallPackage(*context.plane_tools, call_id, std::string(64, '0')).status_code ==
             404,
         "a package outside the chain is not found");
  auto foreign = DeviceContext(world, UserPayload("x"), {"files"}, Executor(), "user:other");
  Expect(LoadSkillCallPackage(*foreign.plane_tools, call_id, version.package_sha256).status_code ==
             404,
         "another owner gets no package");
  std::cout << "ok: skill-exec-hand-off" << '\n';
}

void TestDeviceAdmissionRefresh() {
  World world("device-admission-refresh");
  auto context = DeviceContext(world, UserPayload("count"));
  const auto pending = Run(context, "mixed");
  const auto args = Arguments(pending.client_message.at("tool_calls").at(0));
  const auto call = args.at("skillCallId").get<std::string>();
  const auto sha256 = args.at("packageSha256").get<std::string>();
  const auto& tools = *context.plane_tools;
  const json operation{{"seq", 0}, {"op", "knowledge.search"}, {"args", {{"query", "x"}}}};
  naim::ControllerStore store(world.db_path);
  store.Initialize();

  const auto plane = world.resolution.desired_state.plane_name;
  auto binding = store.LoadPlaneSkillBinding(plane, "mixed")
      .value_or(naim::PlaneSkillBindingRecord{});
  binding.plane_name = plane;
  binding.skill_id = "mixed";
  binding.enabled = false;
  store.UpsertPlaneSkillBinding(binding);
  Expect(LoadSkillCallPackage(tools, call, sha256).status_code == 404 &&
             ServeSkillCallCtx(tools, call, operation).body.at("error") == "skill_unavailable",
         "disabling the binding must stop an open device call using a prepared catalog");
  binding.enabled = true;
  store.UpsertPlaneSkillBinding(binding);
  auto version = *store.LoadSkillVersion("mixed", 1);
  version.review_status = "revoked";
  store.SaveSkillsFactorySkill(*store.LoadSkillsFactorySkill("mixed"), {version});
  Expect(LoadSkillCallPackage(tools, call, sha256).status_code == 404 &&
             ServeSkillCallCtx(tools, call, operation).body.at("error") == "version_not_approved" &&
             world.ctx_calls.empty(),
         "a revoked version must not get its package or execute another context operation");
}

void TestRegexSchemasUsePlaneRunner() {
  World world("regex-schema-placement");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  auto pdf = *store.LoadSkillsFactorySkill("pdf-words");
  auto version = *store.LoadSkillVersion(pdf.id, pdf.current_version);
  auto input = json::parse(version.input_schema_json);
  input["properties"]["query"]["pattern"] = "^required$";
  version.input_schema_json = input.dump();
  version.version = ++pdf.current_version;
  store.SaveSkillsFactorySkill(pdf, {version});

  auto context = DeviceContext(world, UserPayload("count"));
  const auto input_round = Run(context, pdf.id, "regex-input");
  Expect(input_round.client_message.at("tool_calls").at(0).at("function").at("name") == "naim_ctx" &&
             world.run_requests.back().at("inputSchema") == input,
         "the plane runner must validate schema patterns even with a compatible device executor");

  auto mixed = *store.LoadSkillsFactorySkill("mixed");
  version = *store.LoadSkillVersion(mixed.id, mixed.current_version);
  auto output = json::parse(version.output_schema_json);
  output["properties"]["details"] = {
      {"type", "object"}, {"patternProperties", {{"^[a-z]+$", {{"type", "string"}}}}}};
  version.output_schema_json = output.dump();
  version.version = ++mixed.current_version;
  store.SaveSkillsFactorySkill(mixed, {version});
  const auto runs_before = world.run_requests.size();
  context = DeviceContext(world, UserPayload("count"));
  Run(context, mixed.id, "regex-output");
  Expect(world.run_requests.size() > runs_before &&
             world.run_requests.back().at("outputSchema") == output,
         "the plane runner must validate nested patternProperties in the output schema");
}

void TestAnswer() {
  World world("answer");
  auto start = [&](const std::string& skill = "pdf-words",
                   std::optional<std::string> session = std::nullopt) {
    auto context = DeviceContext(world, UserPayload("count"), {"files"}, Executor(), "user",
                                 std::move(session));
    return Run(context, skill).client_message;
  };
  // A completed answer becomes the skill_run result.
  auto message = start();
  const json receipt{{"op", "files.read_bytes"}, {"grantId", "g1"}, {"bytes", 3}};
  auto result =
      Finish(world, message,
             Answer(json::array({Entry(0, "files.read_bytes",
                                       {{"grantId", "g1"}, {"path", "a.pdf"}}, receipt)})));
  Expect(result.at("status") == "ok" && result.at("data") == json{{"count", 1}} &&
             result.at("receipt").at("placement") == "device" &&
             result.at("receipt").at("executor").at("sandbox") == "seatbelt" &&
             result.at("receipt").at("durationMs") == 640 &&
             result.at("receipt").at("ctxReceipts").at(0).at("origin") == "client",
         "the device result becomes the skill_run result with the client receipts");
  auto stored = StoredCall(world, message);
  Expect(stored.status == "completed" && stored.placement == "device" &&
             json::parse(stored.client_journal_json).size() == 1,
         "the call stores the client journal");
  // A repeated answer of a finished call gives the stored result.
  Expect(Finish(world, message, Answer()).at("status") == "ok", "a finished call is not run again");

  const auto failed = [&](const json& answer) {
    return Finish(world, start(), answer).value("error", std::string{});
  };
  auto bad = Answer();
  bad["result"]["status"] = "done";
  Expect(failed(bad) == "client_result_invalid", "an unknown result status is invalid");
  Expect(failed(Answer(json::array(), {{"text", std::string(300 * 1024, 'x')}})) ==
             "client_result_invalid",
         "a result above output_kb is invalid");
  Expect(failed(json("text")) == "client_result_invalid", "a non-object answer is invalid");
  Expect(failed(Answer(json::array({Entry(1, "files.list", json::object())}))) ==
             "client_protocol",
         "a journal with a seq gap is a protocol fault");
  auto violation = Answer(json::array(), json::object(), "failed");
  violation["violation"] = "undeclared_group: knowledge.search";
  Expect(failed(violation) == "skill_violation_reported" && world.Blocks().empty(),
         "a device violation fails the call and does not block the version");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  Expect(store.LoadSkillVersion("pdf-words", 1)->review_status == "approved",
         "the version stays approved");
  auto task_error = Answer(json::array(), json::object(), "failed");
  task_error["error"] = "static_check";
  Expect(failed(task_error) == "static_check", "a client task error keeps its code");

  // The output schema of the version checks the device data.
  const auto factory = MakeFactory();
  auto strict = ProgramVersion("Skill", {"read"});
  strict["outputSchema"] = {{"type", "object"}, {"required", {"count"}}};
  factory.CreateVersion(world.db_path, "pdf-words", strict);
  factory.ApproveVersion(world.db_path, "pdf-words", 2);
  Expect(failed(Answer(json::array(), {{"other", 1}})) == "client_result_invalid" &&
             world.Blocks().empty(),
         "data outside outputSchema is invalid and blocks nothing");

  // unavailable: the plane runs the call once with naim_ctx.
  message = start();
  const auto runs = world.run_requests.size();
  result = Finish(world, message, json{{"status", "unavailable"}});
  Expect(result.contains("client") &&
             result.at("client").at("tool_calls").at(0).at("function").at("name") == "naim_ctx" &&
             world.run_requests.size() == runs + 1 &&
             StoredCall(world, message).placement == "plane",
         "an unavailable executor gives the call to the plane");
  Finish(world, message, Answer());
  stored = StoredCall(world, message);
  Expect(stored.placement == "plane" && stored.status == "suspended",
         "a late naim_skill_exec answer does not take the call back to the device");

  // Foreign owner and session: the history gets skill_call_expired.
  message = start();
  Expect(Finish(world, message, Answer(), "user:other").at("error") == "skill_call_expired",
         "another owner cannot finish the call");
  message = start("pdf-words", std::string("session-1"));
  Expect(Finish(world, message, Answer(), "user").at("error") == "skill_call_expired",
         "a call of a session needs the same session");
  Expect(Finish(world, message, Answer(), "user", std::string("session-1")).at("status") == "ok",
         "the same session finishes the call");
  std::cout << "ok: skill-exec-answer" << '\n';
}

void TestCtxRoute() {
  World world("ctx-route");
  auto context = DeviceContext(world, UserPayload("count"));
  const auto message = Run(context, "mixed").client_message;
  const auto call_id =
      Arguments(message.at("tool_calls").at(0)).at("skillCallId").get<std::string>();
  const auto& tools = *context.plane_tools;
  const json body{{"seq", 1}, {"op", "knowledge.search"}, {"args", {{"query", "tariff"}}}};
  auto reply = ServeSkillCallCtx(tools, call_id, body);
  Expect(reply.status_code == 200 && reply.body.at("ok") == true &&
             reply.body.at("value").size() == 2 && reply.body.at("receipt").at("op") ==
                                                       "knowledge.search" &&
             world.ctx_scopes.back().operation_id == call_id + ":1" &&
             world.ctx_scopes.back().root_skill_id == "mixed",
         "the ctx route runs the backend with the call scope and the operation id");
  reply = ServeSkillCallCtx(tools, call_id, body);
  Expect(reply.status_code == 200 && world.ctx_calls.size() == 1,
         "a stored seq answers again without a second effect");
  auto conflict = body;
  conflict["args"]["query"] = "other";
  Expect(ServeSkillCallCtx(tools, call_id, conflict).status_code == 409,
         "a stored seq with other arguments is a conflict");
  Expect(ServeSkillCallCtx(tools, call_id,
                           {{"seq", 2}, {"op", "knowledge.put"}, {"args", {{"key", "k"}}}})
                     .body.at("error") == "effect_not_allowed",
         "an effect outside the binding is refused");
  Expect(ServeSkillCallCtx(tools, call_id,
                           {{"seq", 2}, {"op", "files.list"}, {"args", json::object()}})
                 .status_code == 403,
         "a device operation is not a controller operation");
  Expect(ServeSkillCallCtx(tools, call_id, {{"seq", "2"}, {"op", "knowledge.search"}})
                 .status_code ==
             400,
         "a wrong body is refused");
  auto foreign = DeviceContext(world, UserPayload("x"), {"files"}, Executor(), "user:other");
  Expect(ServeSkillCallCtx(*foreign.plane_tools, call_id, body).status_code == 404,
         "another owner has no call binding");
  // pdf-words declares only files.
  auto files_only = DeviceContext(world, UserPayload("count"));
  const auto files_message = Run(files_only, "pdf-words", "run-files").client_message;
  const auto files_call =
      Arguments(files_message.at("tool_calls").at(0)).at("skillCallId").get<std::string>();
  Expect(ServeSkillCallCtx(*files_only.plane_tools, files_call, body).status_code == 403,
         "an undeclared ctx group is refused");

  // The answer must list the served entry with the same op and argsSha256.
  const auto device_entry = Entry(0, "files.read_bytes", {{"grantId", "g1"}});
  auto result = Finish(world, message, Answer(json::array({device_entry})));
  Expect(result.at("error") == "client_protocol", "a missing served entry is a protocol fault");
  context = DeviceContext(world, UserPayload("count"));
  const auto second = Run(context, "mixed").client_message;
  const auto second_id =
      Arguments(second.at("tool_calls").at(0)).at("skillCallId").get<std::string>();
  ServeSkillCallCtx(*context.plane_tools, second_id, body);
  auto wrong = Entry(1, "knowledge.search", {{"query", "changed"}});
  Expect(Finish(world, second, Answer(json::array({device_entry, wrong}))).at("error") ==
             "client_protocol",
         "a served entry with other arguments is a protocol fault");
  context = DeviceContext(world, UserPayload("count"));
  const auto third = Run(context, "mixed").client_message;
  const auto third_id =
      Arguments(third.at("tool_calls").at(0)).at("skillCallId").get<std::string>();
  ServeSkillCallCtx(*context.plane_tools, third_id, body);
  result = Finish(world, third,
                  Answer(json::array({device_entry,
                                      Entry(1, "knowledge.search", {{"query", "tariff"}},
                                            {{"op", "forged"}})})));
  Expect(result.at("status") == "ok" &&
             result.at("receipt").at("ctxReceipts").at(0).at("op") == "knowledge.search" &&
             !result.at("receipt").at("ctxReceipts").at(0).contains("origin"),
         "a served entry keeps the receipt of the plane");
  Expect(ServeSkillCallCtx(*context.plane_tools, third_id, body).status_code == 404,
         "a finished call has no ctx route");
  std::cout << "ok: skill-exec-ctx-route" << '\n';
}

void TestStoreColumns() {
  World world("exec-store");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  naim::SkillCallRecord call;
  call.id = std::string(32, 'a');
  call.plane_name = "tools-plane";
  call.owner_kind = "user";
  call.tool_call_id = "run-1";
  call.skill_id = "pdf-words";
  call.version = 1;
  call.status = "suspended";
  call.placement = "device";
  store.InsertSkillCall(call);
  auto loaded = *store.LoadSkillCall(call.id);
  Expect(loaded.placement == "device" && loaded.client_journal_json == "[]",
         "a new call stores its placement");
  loaded.status = "completed";
  loaded.client_journal_json = R"([{"seq":0}])";
  Expect(store.UpdateSkillCall(loaded, "suspended"), "the call updates");
  loaded = *store.LoadSkillCall(call.id);
  Expect(loaded.client_journal_json == R"([{"seq":0}])" && loaded.placement == "device",
         "a finished call keeps its client journal");
  std::cout << "ok: skill-exec-store" << '\n';
}

void TestRoutes() {
  World world("exec-routes");
  const PlaneSkillCallHttpService service(
      [&](const std::string& plane, const InteractionRequestContext& context,
          std::optional<InteractionValidationError>* error) {
        Expect(plane == "tools-plane", "the route names the plane");
        return PlaneTools::Prepare(world.resolution, context, world.backends, error);
      });
  const std::string interaction = "/api/v1/planes/tools-plane/interaction/";
  const auto post = [&](const std::string& route, const json& body,
                        const std::string& method = "POST") {
    HttpRequest request;
    request.method = method;
    request.body = body.is_null() ? "" : body.dump();
    request.path = interaction + route;
    const auto response = service.Handle(RoutedRequest(request), "user", std::nullopt);
    Expect(response.has_value(), "the route is a skill call route");
    return std::make_pair(response->status_code, json::parse(response->body, nullptr, false));
  };
  int status = 0;
  json body;
  std::tie(status, body) =
      post("skill-runs", {{"skillId", "kv-count"}, {"arguments", {{"query", "x"}}}});
  Expect(status == 200 && body.at("status") == "completed" &&
             body.at("result").at("data").at("hits") == 2,
         "skill-runs runs a plane skill without a model turn");
  std::tie(status, body) =
      post("skill-runs", {{"skillId", "pdf-words"},
                          {"arguments", {{"query", "x"}}},
                          {"naim_ctx",
                           {{"capabilities", {"files"}}, {"executor", ExecutorJson()}}}});
  Expect(status == 200 && body.at("status") == "tool_required" &&
             body.at("message").at("tool_calls").at(0).at("function").at("name") ==
                 "naim_skill_exec",
         "skill-runs uses the placement rule");
  const auto message = body.at("message");
  const auto call = message.at("tool_calls").at(0);
  const auto arguments = Arguments(call);
  HttpRequest package;
  package.method = "GET";
  package.path = interaction + "skill-calls/" + arguments.at("skillCallId").get<std::string>() +
                 "/packages/" + arguments.at("packageSha256").get<std::string>();
  const auto blob = service.Handle(RoutedRequest(package), "user", std::nullopt);
  Expect(blob && blob->status_code == 200 &&
             arguments.at("packageSha256") == naim::ComputeSha256Hex(blob->body),
         "the package route answers through the HTTP service");
  std::tie(status, body) = post(
      "skill-runs",
      {{"messages", json::array({message, {{"role", "tool"},
                                           {"tool_call_id", call.at("id")},
                                           {"content", Answer().dump()}}})},
       {"naim_ctx", {{"capabilities", {"files"}}, {"executor", ExecutorJson()}}}});
  Expect(status == 200 && body.at("status") == "completed" &&
             body.at("result").at("receipt").at("placement") == "device",
         "skill-runs finishes the device call with its answer");
  Expect(post("skill-runs", {{"skillId", "kv-count"}}).first == 400 &&
             post("skill-runs", {{"skillId", "kv-count"}, {"arguments", json::object()},
                                 {"other", 1}})
                     .first == 400 &&
             post("skill-runs", json::object(), "GET").first == 405 &&
             post("skill-calls/" + std::string(32, 'a') + "/ctx",
                  {{"seq", 0}, {"op", "knowledge.search"}, {"args", json::object()}})
                     .first == 404,
         "the routes refuse wrong requests");
  HttpRequest other;
  other.path = interaction + "chat/completions";
  Expect(!service.Handle(RoutedRequest(other), "user", std::nullopt),
         "other routes are not skill call routes");
  std::cout << "ok: skill-exec-routes" << '\n';
}

}  // namespace

std::string CallIdOf(const json& client_message) {
  return Arguments(client_message.at("tool_calls").at(0)).at("skillCallId").get<std::string>();
}

// Findings of the review: client answers that the controller must refuse.
void TestAnswerHardening() {
  World world("answer-hardening");
  auto start = [&](const std::string& skill) {
    auto context = DeviceContext(world, UserPayload("count"));
    return std::make_pair(Run(context, skill).client_message, context.plane_tools);
  };
  // unavailable after served operations would repeat their effects.
  auto [mixed, mixed_tools] = start("mixed");
  const json body{{"seq", 1}, {"op", "knowledge.search"}, {"args", {{"query", "q"}}}};
  Expect(ServeSkillCallCtx(*mixed_tools, CallIdOf(mixed), body).status_code == 200,
         "the plane serves one operation");
  Expect(Finish(world, mixed, json{{"status", "unavailable"}}).at("error") == "client_protocol",
         "unavailable after served operations is a protocol fault");
  // Unserved entries: a controller operation, an unknown operation and a
  // group that the version does not declare.
  for (const auto& entry :
       {Entry(0, "knowledge.search", {{"query", "q"}}), Entry(0, "disk.read", json::object()),
        Entry(0, "devices.command", json::object())}) {
    const auto message = start("pdf-words").first;
    Expect(Finish(world, message, Answer(json::array({entry}))).at("error") == "client_protocol",
           "an unserved entry that the client cannot do is refused: " +
               entry.at("op").get<std::string>());
  }
  Expect(Finish(world, start("pdf-words").first,
                Answer(json::array({Entry(0, "clock.now", json::object())})))
                 .at("status") == "ok",
         "clock and random entries need no group");
  // executor: four short texts only.
  for (const auto& executor : {json{{"os", "macos"}, {"extra", "x"}},
                               json{{"os", std::string(65, 'x')}}, json("seatbelt")}) {
    auto answer = Answer();
    answer["executor"] = executor;
    Expect(Finish(world, start("pdf-words").first, answer).at("error") == "client_protocol",
           "an executor outside its shape is refused");
  }
  // A failed answer gets a fixed error code.
  auto weird = Answer(json::array(), json::object(), "failed");
  weird["error"] = "skill_blocked: " + std::string(2000, 'x');
  const auto failed = Finish(world, start("pdf-words").first, weird);
  Expect(failed.at("error") == "client_failed" &&
             failed.at("message").get<std::string>().size() <= 500,
         "a client error text is not an error code and is bounded");
  auto timeout = Answer(json::array(), json::object(), "failed");
  timeout["error"] = "timeout";
  Expect(Finish(world, start("pdf-words").first, timeout).at("error") == "timeout",
         "a known executor error keeps its code");
  std::cout << "ok: skill-exec-answer-hardening" << '\n';
}

// Two requests that loaded the same call: only the first claim writes.
void TestClaimRace() {
  World world("claim-race");
  auto context = DeviceContext(world, UserPayload("count"));
  const auto message = Run(context, "mixed").client_message;
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  auto first = *store.LoadSkillCall(CallIdOf(message));
  auto second = first;
  first.status = "running";
  Expect(store.UpdateSkillCall(first, "suspended"), "the first claim wins");
  first.status = "suspended";
  first.journal_json = R"([{"seq":0}])";
  Expect(store.UpdateSkillCall(first, "running"), "the first request writes its journal");
  second.status = "running";
  Expect(!store.UpdateSkillCall(second, "suspended"),
         "an older copy cannot claim the call although its status matches again");
  Expect(store.LoadSkillCall(CallIdOf(message))->journal_json == R"([{"seq":0}])",
         "the journal of the first request stays");

  // Concurrent ctx requests: every answered operation stays in the journal.
  auto backends = world.backends;
  backends.ctx = [](const PlaneToolsScope&, const std::string& op, const json&, int) {
    return PlaneCtxReply{json::array(), json{{"op", op}}};
  };
  context.plane_tools = PlaneTools::Prepare(world.resolution, context, backends, &ignored);
  const auto call_id = CallIdOf(Run(context, "mixed", "run-race").client_message);
  std::vector<int> statuses(8, 0);
  std::vector<std::thread> threads;
  for (int seq = 0; seq < 8; ++seq) {
    threads.emplace_back([&, seq] {
      statuses[seq] = ServeSkillCallCtx(*context.plane_tools, call_id,
                                        {{"seq", seq},
                                         {"op", "knowledge.search"},
                                         {"args", {{"query", std::to_string(seq)}}}})
                          .status_code;
    });
  }
  for (auto& thread : threads) thread.join();
  const auto journal = json::parse(store.LoadSkillCall(call_id)->journal_json);
  std::size_t answered = 0;
  for (int seq = 0; seq < 8; ++seq) {
    Expect(statuses[seq] == 200 || statuses[seq] == 409, "a request is served or refused");
    if (statuses[seq] != 200) continue;
    ++answered;
    Expect(std::any_of(journal.begin(), journal.end(),
                       [&](const json& entry) { return entry.at("seq") == seq; }),
           "an answered operation is in the journal");
  }
  Expect(answered >= 1 && journal.size() == answered, "no served entry is lost");
  std::cout << "ok: skill-exec-claim-race" << '\n';
}

void TestServedJournalLimit() {
  World world("journal-limit");
  auto backends = world.backends;
  backends.ctx = [](const PlaneToolsScope&, const std::string&, const json&, int) {
    return PlaneCtxReply{json(std::string(17 * 1024 * 1024, 'x')), json::object()};
  };
  auto context = DeviceContext(world, UserPayload("count"));
  context.plane_tools = PlaneTools::Prepare(world.resolution, context, backends, &ignored);
  const auto call_id = CallIdOf(Run(context, "mixed").client_message);
  const auto serve = [&](int seq) {
    return ServeSkillCallCtx(*context.plane_tools, call_id,
                             {{"seq", seq}, {"op", "knowledge.search"}, {"args", json::object()}});
  };
  Expect(serve(0).status_code == 200, "a journal below the limit is served");
  const auto over = serve(1);
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  Expect(over.status_code == 409 && over.body.at("error") == "journal_limit" &&
             store.LoadSkillCall(call_id)->status == "failed",
         "a journal above 32 MiB ends the call");
  std::cout << "ok: skill-exec-journal-limit" << '\n';
}

void TestDeviceExpiryAndMigration() {
  World world("exec-expiry");
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  for (const auto* placement : {"device", "plane"}) {
    naim::SkillCallRecord call;
    call.id = std::string(31, placement[0]) + "1";
    call.plane_name = "tools-plane";
    call.tool_call_id = "run-1";
    call.skill_id = "pdf-words";
    call.version = 1;
    call.status = "suspended";
    call.placement = placement;
    call.expires_at = "2099-01-01 00:00:00";
    store.InsertSkillCall(call);
    call.status = "running";
    Expect(store.UpdateSkillCall(call, "suspended"), "the call updates");
    const bool kept = store.LoadSkillCall(call.id)->expires_at == "2099-01-01 00:00:00";
    Expect(kept == (std::string(placement) == "device"),
           "an update keeps the 24 hour expiry of a device call and renews a plane call");
  }

  // A store of the program skills stage without the new columns.
  const auto old_path = (world.root / "old.sqlite").string();
  sqlite3* db = nullptr;
  Expect(sqlite3_open(old_path.c_str(), &db) == SQLITE_OK, "the old store opens");
  const char* old_schema =
      "CREATE TABLE skill_calls (id TEXT PRIMARY KEY, plane_name TEXT NOT NULL, "
      "owner_kind TEXT NOT NULL DEFAULT '', owner_user_id INTEGER, session_id TEXT NOT NULL "
      "DEFAULT '', knowledge_json TEXT NOT NULL DEFAULT '{}', tool_call_id TEXT NOT NULL, "
      "skill_id TEXT NOT NULL, version INTEGER NOT NULL, package_sha256 TEXT NOT NULL DEFAULT "
      "'', arguments_json TEXT NOT NULL DEFAULT '{}', journal_json TEXT NOT NULL DEFAULT '[]', "
      "pending_json TEXT NOT NULL DEFAULT 'null', status TEXT NOT NULL, result_json TEXT NOT "
      "NULL DEFAULT 'null', duration_ms INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT NULL "
      "DEFAULT CURRENT_TIMESTAMP, updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, "
      "expires_at TEXT NOT NULL);"
      "INSERT INTO skill_calls(id, plane_name, tool_call_id, skill_id, version, status, "
      "expires_at) VALUES('" "cccccccccccccccccccccccccccccccc" "', 'p', 'run-1', 's', 1, "
      "'suspended', '2099-01-01 00:00:00');";
  Expect(sqlite3_exec(db, old_schema, nullptr, nullptr, nullptr) == SQLITE_OK,
         "the old schema is written");
  sqlite3_close(db);
  naim::ControllerStore migrated(old_path);
  migrated.Initialize();
  const auto old_call = migrated.LoadSkillCall(std::string(32, 'c'));
  Expect(old_call && old_call->placement == "plane" && old_call->client_journal_json == "[]" &&
             old_call->revision == 0,
         "EnsureColumn adds placement, client_journal_json and revision to an old store");
  std::cout << "ok: skill-exec-expiry-migration" << '\n';
}

// Maglev sends provided-only requests: they take naim_ctx and skill_ids.
void TestProvidedOnly() {
  World world("provided-only");
  json payload{{"context_mode", "provided_only"},
               {"store", false},
               {"web_lookup_disabled", true},
               {"skill_ids", json::array({"notes"})},
               {"messages", json::array({{{"role", "user"}, {"content", "count"}}})},
               {"naim_ctx", {{"capabilities", {"files"}}, {"executor", ExecutorJson()}}}};
  ProvidedContextPolicy{}.Validate(payload);
  InteractionRequestContext context;
  const auto error =
      InteractionRequestValidator{}.ValidateAndNormalizeRequest(world.resolution, payload,
                                                                &context);
  Expect(!error && context.naim_ctx_capabilities == std::vector<std::string>{"files"} &&
             context.naim_ctx_executor.has_value(),
         "a provided-only request keeps naim_ctx");
  context.owner_kind = "user";
  context.plane_tools = world.Prepare(&context, &ignored);
  Expect(context.plane_tools != nullptr &&
             Run(context, "pdf-words").client_message.at("tool_calls").at(0).at("function").at(
                 "name") == "naim_skill_exec",
         "a provided-only request reaches the client executor");

  // The upstream body: explicit skill instructions and the skill index come
  // first in the one system message; no other context and no internal keys.
  auto body = context.payload;
  body["messages"] = json::array({{{"role", "system"}, {"content", "Client rules."}},
                                  {{"role", "user"}, {"content", "count"}}});
  body[PlaneSkillsService::kSystemInstructionPayloadKey] =
      "Skills currently applied for this request:\n\nSkill: Notes\nInstructions:\nBe short.";
  body[PlaneSkillsService::kSkillResolutionModePayloadKey] = "explicit";
  body[kPlaneToolsSystemInstructionPayloadKey] = context.plane_tools->SystemInstruction();
  const auto policy = InteractionCompletionPolicySupport{}.ResolvePolicy(
      world.resolution.desired_state, body);
  const auto upstream =
      json::parse(BuildInteractionUpstreamBodyPayload(world.resolution, body, false, policy, false));
  const auto& system = upstream.at("messages").at(0);
  const auto text = system.at("content").get<std::string>();
  Expect(system.at("role") == "system" && upstream.at("messages").size() == 3 &&
             text.starts_with("Skills currently applied for this request:") &&
             text.find("\n- pdf-words") != std::string::npos &&
             upstream.at("messages").at(1) == body.at("messages").at(0) &&
             upstream.at("messages").at(2) == body.at("messages").at(1),
         "provided-only adds the explicit skills and the skill index before the client messages");
  for (const auto& [key, value] : upstream.items()) {
    Expect(!key.starts_with("_naim") && key != "skill_ids" && key != "naim_ctx",
           "no internal key reaches the model: " + key);
  }
  std::cout << "ok: skill-exec-provided-only" << '\n';
}

int plane_skill_call_http_service_tests() {
  TestExecutorParse();
  TestPlacement();
  TestHandOffAndPackage();
  TestDeviceAdmissionRefresh();
  TestRegexSchemasUsePlaneRunner();
  TestAnswer();
  TestCtxRoute();
  TestStoreColumns();
  TestRoutes();
  TestAnswerHardening();
  TestClaimRace();
  TestServedJournalLimit();
  TestDeviceExpiryAndMigration();
  TestProvidedOnly();
  return 0;
}
