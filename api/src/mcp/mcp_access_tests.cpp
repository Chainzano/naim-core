#include "naim/api/http/controller_http_route_handlers.h"
#include "default_settings.h"
#include "naim/api/mcp/mcp_http.h"
#include "naim/api/mcp/mcp_operations.h"
#include "naim/api/mcp/mcp_tool_calls.h"
#include "naim/operations/operation_input_schema.h"
#include "naim/operations/operation_registry.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_service.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include "ssh_session_test_support.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthSupportService;

int mcp_access_tests() {
  using namespace naim::controller;
  using Json = nlohmann::json;
  const auto path =
      std::filesystem::temp_directory_path() /
      ("naim-mcp-access-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(path);
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{path};
  const auto database = (path / "controller.sqlite").string();
  naim::ControllerStore store(database);
  store.Initialize();
  const auto owner =
      store.CreateBootstrapAdmin("fixture-owner");
  AuthSupportService auth;
  McpKeys keys(database);
  auto issued =
      keys.Issue(owner.id, {{"name", "Read check"},
                            {"model", "Fixture external model"},
                            {"permissions", {{"models", {{"read", true}}}}}});
  const std::string secret = issued.at("secret");
  const auto check = [](bool condition, const char *message) {
    if (!condition)
      throw std::runtime_error(message);
  };
  {
    auto restricted = keys.Read(issued.at("key").at("id"));
    restricted["permissions"]["training"] = {{"read", true}, {"manage", true}};
    restricted["owner_role"] = "admin";
    restricted["model_delete"] = "none";
    for (const auto &operation : naim::operations::OperationRegistry::All()) {
      const auto &name = operation.name;
      if (name == "training.storage.plan" || name == "training.storage.execute")
        check(!McpOperationAllowed(restricted, operation),
              "local cleanup bypassed the key deletion policy");
      if (name == "training.storage.nodes")
        check(McpOperationAllowed(restricted, operation),
              "read-only storage status required deletion permission");
    }
  }
  {
    auto read_key = keys.Read(issued.at("key").at("id"));
    read_key["permissions"]["knowledge"] = {{"read", true}, {"manage", false}};
    int found = 0;
    for (const auto &operation : naim::operations::OperationRegistry::All()) {
      const auto &name = operation.name;
      if (name == "knowledge.graph.overview" ||
          name == "knowledge.graph.neighborhood" || name == "knowledge.route") {
        check(McpOperationAllowed(read_key, operation),
              "knowledge graph reads required write permission");
        ++found;
      }
    }
    check(found == 3, "knowledge navigation operations are missing");
  }
  int dispatches = 0;
  auto callback = [&](const HttpRequest &request) {
    ++dispatches;
    check(request.mcp_identity &&
              request.mcp_identity->owner_user_id == owner.id,
          "MCP did not pass its verified principal");
    check(request.headers.find("authorization") == request.headers.end() &&
              request.headers.find("cookie") == request.headers.end(),
          "caller credentials reached the domain handler");
    if (request.path == "/api/v1/training/runs") {
      check(request.query_params.contains("view") &&
                request.query_params.at("view") == "summary",
            "history fetched full graphs before compacting its result");
      return HttpResponse{200, "application/json",
          Json{{"runs", Json::array({{{"id", "fixture-run"}, {"status", "completed"}},
                                    {{"id", "foreign-run"}, {"status", "completed"}}})}}.dump(), {}};
    }
    if (request.path == "/api/v1/training/drafts" && request.method == "POST")
      return HttpResponse{
          201,
          "application/json",
          Json{{"draft",
                {{"id", "oversized-draft"},
                 {"graph", {{"large", std::string(80000, 'x')}}}}}}
              .dump(),
          {}};
    if (request.path ==
        "/api/v1/training/runs/fixture-run/blocks/missing/recover")
      return HttpResponse{
          404, "application/json", R"({"message":"Block not found."})", {}};
    if (request.path == "/api/v1/training/runs/fixture-run/results")
      return HttpResponse{
          200,
          "application/json",
          Json{{"results", Json::array({{{"block_id", "save"},
                                         {"result",
                                          {{"sha256", std::string(64, 'a')},
                                           {"large", std::string(80000, 'x')},
                                           {"measured_score", 0.9}}}}})}}
              .dump(),
          {}};
    if (request.path == "/api/v1/training/runs/fixture-run")
      return HttpResponse{
          200,
          "application/json",
          Json{{"run",
                {{"id", "fixture-run"},
                 {"graph", {{"large", std::string(80000, 'x')}}},
                 {"catalogue", {{"large", std::string(80000, 'x')}}},
                 {"stages",
                  Json::array(
                      {{{"key", "fit"},
                        {"status", "running"},
                        {"settings",
                         {{"public_parameter", 7},
                          {"large", std::string(80000, 'x')}}},
                        {"result", {{"sha256", std::string(64, 'a')}}}}})}}}}
              .dump(),
          {}};
    return HttpResponse{
        200,
        "application/json",
        Json{{"items",
              Json::array(
                  {{{"id", "model-one"},
                    {"name", "Model one"},
                    {"size_bytes", 99},
                    {"quantization", "FP16"},
                    {"acceptance", {{"evidence", std::string(80000, 'x')}}}},
                   {{"id", "model-two"}, {"name", "Model two"}}})},
             {"access_token", "fixture-secret"}}
            .dump(),
        {}};
  };
  const auto run = [&](Json input, const std::string &token,
                       const McpDispatch &dispatch) {
    const std::string tool = input.at("tool");
    input.erase("tool");
    McpToolCalls calls(database, dispatch);
    return calls.Run(calls.Authenticate(token), tool, input, "");
  };
  const auto call = [&](const Json &input, const std::string &token = "") {
    return run(input, token.empty() ? secret : token, callback);
  };
  auto response = call({{"tool", "naim_read"},
                        {"operation", "models.list"},
                        {"options", {{"limit", 1}}}});
  check(response.status_code == 200 && dispatches == 1,
        "permitted read failed");
  const auto value = Json::parse(response.body);
  check(value.at("data").at("items").size() == 1 &&
            value.at("pages").at(0).at("next_offset") == 1,
        "bounded read lost its continuation");
  check(value.at("data").at("items")[0].at("size_bytes") == 99 &&
            value.at("data").at("items")[0].at("quantization") == "FP16" &&
            response.body.size() < 8000,
        "model summary lost size or precision or retained the full report");
  check(response.body.find("fixture-secret") == std::string::npos,
        "read response leaked a secret");
  response = call({{"tool", "naim_read"}, {"operation", "knowledge.status"}});
  check(response.status_code == 403 && dispatches == 1,
        "one module opened another module");
  response = call({{"tool", "naim_apply"},
                   {"operation", "models.delete"},
                   {"request_id", "delete-1"},
                   {"arguments", {{"body", {{"model_id", "model-one"}}}}}});
  check(response.status_code == 403 && dispatches == 1,
        "read key deleted a model");
  response =
      call({{"tool", "naim_describe"}, {"operation", "knowledge.search"}});
  check(response.status_code == 404 && dispatches == 1,
        "schema lookup leaked an inaccessible operation");
  response = call({{"tool", "naim_discover"}});
  check(response.status_code == 200 &&
            response.body.find("knowledge.search") == std::string::npos,
        "discovery ignored permissions");
  bool refused = false;
  try {
    call({{"tool", "naim_read"}, {"operation", "models.list"}}, "invalid-key");
  } catch (const McpKeyAuthenticationError &) {
    refused = true;
  }
  check(refused && dispatches == 1, "invalid key reached a domain handler");
  // Only a personal session can manage keys.
  HttpRequest management;
  management.method = "POST";
  management.path = "/api/v1/mcp/keys";
  management.headers["authorization"] = "Bearer " + secret;
  management.headers["content-type"] = "application/json";
  management.body = "{}";
  check(HandleMcpRequest(database, auth, naim::test::kDefaultSettings, RoutedRequest(management),
                         callback)
                ->status_code == 401,
        "MCP key issued another key");
  management.headers.erase("authorization");
  management.headers["cookie"] =
      "naim.sid=" + auth.CreateControllerSession(store, owner.id, "web");
  management.headers["origin"] = "https://untrusted.invalid";
  check(HandleMcpRequest(database, auth, naim::test::kDefaultSettings, RoutedRequest(management),
                         callback)
                ->status_code == 403,
        "key management ignored Origin");
  management.headers.erase("cookie");
  management.headers.erase("origin");
  management.headers["x-naim-session-token"] = naim::test::OpenSshSession(store, owner.id, "cli");
  management.method = "GET";
  management.body.clear();
  check(HandleMcpRequest(database, auth, naim::test::kDefaultSettings, RoutedRequest(management),
                         callback)
                ->status_code == 200,
        "an SSH session cannot list personal MCP keys");
  const auto redacted = McpCompactResult(
      {{"max_tokens", 10},
       {"parameters",
        {{"ctc_beam_tokens", 64}, {"access_token", "private-fixture"}}},
       {"schema",
        {{"properties", {{"ctc_beam_tokens", {{"type", "integer"}}}}}}},
       {"capabilities_json",
        R"({"access_token":"private-fixture","gpu_count":2})"}},
      Json::object());
  check(redacted.at("data").at("max_tokens") == 10 &&
            redacted.at("data").at("parameters").at("ctc_beam_tokens") == 64 &&
            redacted.at("data")
                    .at("schema")
                    .at("properties")
                    .at("ctc_beam_tokens")
                    .at("type") == "integer" &&
            redacted.at("data").at("capabilities_json").at("gpu_count") == 2 &&
            redacted.dump().find("private-fixture") == std::string::npos,
        "serialized JSON leaked credentials or removed public token settings");
  const auto find_operation =
      [&](std::string_view name) -> const naim::operations::Operation & {
    const auto *found = naim::operations::OperationRegistry::Find(name);
    check(found != nullptr, "an MCP operation is missing");
    return *found;
  };
  for (const auto *operation :
       {"training.draft.create", "training.draft.update",
        "training.plan.create"}) {
    const auto schema = naim::operations::OperationInputSchema::Of(
        find_operation(operation));
    check(schema.at("properties")
              .at("body")
              .at("properties")
              .contains("experiment_budget_id"),
          "MCP draft schema omitted the shared experiment budget");
  }
  const auto &draft =
      find_operation("training.draft.read");
  const auto &recover = find_operation("training.recover");
  const auto recover_schema = naim::operations::OperationInputSchema::Of(recover);
  const auto recovery_request = McpOperationRequest(
      recover, {{"id", "run-one"},
                {"action_id", "cleanup"},
                {"body", {{"action", "new_attempt"}}}});
  check(recover_schema
                .at("properties")
                .at("body")
                .at("properties")
                .contains("executor_update") &&
            recover_schema
                    .at("properties")
                    .at("body")
                    .at("properties")
                    .at("update_pending_executor")
                    .at("type") == "boolean",
        "MCP recovery hid compatible executor updates from callers");
  check(recovery_request.path ==
            "/api/v1/training/runs/run-one/blocks/cleanup/recover",
        "recovery did not address the recorded graph block");
  const auto progress_request = McpOperationRequest(
      find_operation("training.events"),
      {{"id", "job-one"}, {"query", {{"after", "7"}, {"limit", "2"}}}});
  check(progress_request.query_params.at("after") == "7" &&
            progress_request.query_params.at("limit") == "2",
        "operation query values were not retained");
  bool rejected = false;
  try {
    McpOperationRequest(draft, {{"id", "../../auth/ssh-keys"}});
  } catch (const std::exception &) {
    rejected = true;
  }
  check(rejected, "operation parameters escaped the registered route");
  auto training_key =
      keys.Issue(owner.id, {{"name", "Progress read"},
                            {"model", "Fixture"},
                            {"permissions", {{"training", {{"read", true}}}}}});
  store.UpsertModelTrainingRun(
      {"fixture-run", Json{{"graph", Json::object()},
                           {"operator", {{"user_id", owner.id}}},
                           {"stages", Json::array()}}
                          .dump()});
  store.UpsertModelTrainingRun(
      {"foreign-run", Json{{"operator", {{"user_id", owner.id + 1}}},
                            {"stages", Json::array()}}.dump()});
  response = call({{"tool", "naim_read"}, {"operation", "training.runs"}},
                  training_key.at("secret"));
  const auto history = Json::parse(response.body).at("data").at("runs");
  check(response.status_code == 200 && history.size() == 1 &&
            history[0].at("id") == "fixture-run",
        "summary history changed owner isolation");
  response = call({{"tool", "naim_read"},
                   {"operation", "training.run.read"},
                   {"arguments", {{"id", "fixture-run"}}}},
                  training_key.at("secret"));
  check(response.status_code == 200 && response.body.size() < 8000 &&
            Json::parse(response.body)
                    .at("data")
                    .at("run")
                    .at("stages")[0]
                    .at("status") == "running",
        "progress default included full settings or lost stage status");
  response =
      call({{"tool", "naim_read"},
            {"operation", "training.run.read"},
            {"arguments", {{"id", "fixture-run"}}},
            {"options",
             {{"detail", true},
              {"select",
               Json::array({"/run/stages/0/settings/public_parameter"})}}}},
           training_key.at("secret"));
  check(response.status_code == 200 &&
            Json::parse(response.body)
                    .at("data")
                    .at("/run/stages/0/settings/public_parameter") == 7,
        "a selected stage detail was not available");
  response = call({{"tool", "naim_read"},
                   {"operation", "training.results"},
                   {"arguments", {{"id", "fixture-run"}}}},
                  training_key.at("secret"));
  check(response.status_code == 200 && response.body.size() < 8000 &&
            Json::parse(response.body)
                    .at("data")
                    .at("results")[0]
                    .at("result")
                    .at("detail_fields")
                    .size() == 3,
        "results did not summarize large reports with discoverable fields");
  response =
      call({{"tool", "naim_read"},
            {"operation", "training.results"},
            {"arguments", {{"id", "fixture-run"}}},
            {"options",
             {{"detail", true},
              {"select", Json::array({"/results/0/result/measured_score"})}}}},
           training_key.at("secret"));
  check(response.status_code == 200 &&
            Json::parse(response.body)
                    .at("data")
                    .at("/results/0/result/measured_score") == 0.9,
        "selected measured result was not available");
  const auto selected_page = McpCompactResult(
      {{"run", {{"stages", Json::array({1, 2})}}}},
      {{"select", Json::array({"/run/stages"})}, {"limit", 1}});
  const auto page_pointer = Json::json_pointer(
      selected_page.at("pages")[0].at("path").get<std::string>());
  check(selected_page.at("data").at(page_pointer) == Json::array({1}),
        "pagination pointer did not address the selected response data");
  const auto write_key = keys.Issue(
      owner.id,
      {{"name", "Receipt check"},
       {"model", "Fixture"},
       {"permissions", {{"training", {{"read", true}, {"manage", true}}}}}});
  const Json create{{"tool", "naim_apply"},
                    {"operation", "training.draft.create"},
                    {"request_id", "large-draft-1"},
                    {"arguments", {{"body", Json::object()}}}};
  response = call({{"tool", "naim_apply"},
                   {"operation", "training.recover"},
                   {"request_id", "missing-recovery"},
                   {"arguments",
                    {{"id", "fixture-run"},
                     {"action_id", "missing"},
                     {"body", {{"action", "new_attempt"}}}}},
                   {"options", {{"select", Json::array({"/run/status"})}}}},
                  write_key.at("secret"));
  check(Json::parse(response.body).at("status_code") == 404 &&
            Json::parse(response.body).at("data").at("message") ==
                "Block not found.",
        "selected success fields hid the failure reason");
  const auto first_receipt = call(create, write_key.at("secret"));
  const auto before_repeat = dispatches;
  const auto repeated_receipt = call(create, write_key.at("secret"));
  check(first_receipt.status_code == 200 && first_receipt.body.size() < 8000 &&
            Json::parse(first_receipt.body).at("data").at("draft_id") ==
                "oversized-draft" &&
            repeated_receipt.body == first_receipt.body &&
            dispatches == before_repeat,
        "oversized mutation lost its bounded receipt or executed twice");
  // Exercise the real Training route, including revision and receipt handling.
  ControllerRequestSupport training_support;
  TrainingService training(training_support, {});
  const auto real_call = [&](const Json &input, const std::string &bearer = "") {
    return run(input, bearer.empty() ? write_key.at("secret") : Json(bearer),
        [&](const HttpRequest &domain) {
          const auto routed =
              TrainingHttpRouteHandler(training, naim::test::kDefaultSettings).TryHandle(
                  database, path.string(), RoutedRequest(domain));
          check(routed.has_value(), "MCP Training request was not routed");
          return *routed;
        });
  };
  const auto created = Json::parse(real_call({
      {"tool", "naim_apply"}, {"operation", "training.draft.create"},
      {"request_id", "real-draft-create"},
      {"arguments", {{"body", {{"output_name", "Original"},
                               {"gpu_budget_hours", 0},
                               {"graph", {{"nodes", Json::array()},
                                          {"edges", Json::array()}}}}}}}}).body);
  check(created.at("status_code") == 201, "real MCP draft creation failed");
  const auto draft_id = created.at("data").at("draft").at("id");
  const Json edit = {{"tool", "naim_apply"},
                    {"operation", "training.draft.update"},
                    {"request_id", "real-draft-edit"},
                    {"arguments", {{"id", draft_id},
                                   {"body", {{"revision", 1},
                                             {"output_name", "Revised"}}}}}};
  const auto edited = real_call(edit);
  const auto saved = Json::parse(edited.body);
  check(saved.at("status_code") == 200 &&
            saved.at("data").at("draft").at("revision") == 2 &&
            saved.at("data").at("draft").at("output_name") == "Revised",
        "MCP could not update a real saved draft");
  check(real_call(edit).body == edited.body,
        "a repeated MCP draft edit did not reuse its receipt");
  auto stale = edit;
  stale["request_id"] = "real-draft-stale-revision";
  check(Json::parse(real_call(stale).body).at("status_code") == 409,
        "MCP draft edit ignored a stale saved revision");

  TrainingBudgetLedger ledger(database);
  const auto budget = ledger.Create("Owned experiment", 24, owner.id, owner.id);
  const auto foreign =
      ledger.Create("Other experiment", 24, owner.id + 1, owner.id + 1);
  const Json read_budget{{"tool", "naim_read"},
                         {"operation", "training.budget.read"},
                         {"arguments", {{"id", budget.at("id")}}}};
  const auto read_receipt =
      Json::parse(real_call(read_budget, training_key.at("secret")).body);
  check(read_receipt.at("status_code") == 200 &&
            read_receipt.at("data").at("budget").at("limit_hours") == 24,
        "a read-only Training key could not read its experiment budget");
  const auto key_limit =
      keys.Read(write_key.at("key").at("id")).at("gpu_limit_hours");
  const Json increase{
      {"tool", "naim_apply"},
      {"operation", "training.budget.increase"},
      {"request_id", "owned-budget-increase"},
      {"arguments",
       {{"id", budget.at("id")}, {"body", {{"limit_hours", 24.5}}}}}};
  check(real_call(increase, training_key.at("secret")).status_code == 403,
        "a read-only Training key increased an experiment budget");
  const auto increased = real_call(increase);
  check(Json::parse(increased.body).at("status_code") == 200 &&
            ledger.Read(budget.at("id")).at("limit_hours") == 24.5 &&
            real_call(increase).body == increased.body &&
            ledger.History(budget.at("id")).size() == 2,
        "experiment increase failed or a repeated request changed its history");
  check(keys.Read(write_key.at("key").at("id")).at("gpu_limit_hours") ==
            key_limit,
        "an experiment increase changed the permanent key allowance");
  auto other_read = read_budget;
  other_read["arguments"]["id"] = foreign.at("id");
  check(real_call(other_read).status_code == 404,
        "a key read another owner's experiment budget");
  auto other_increase = increase;
  other_increase["request_id"] = "foreign-budget-increase";
  other_increase["arguments"]["id"] = foreign.at("id");
  check(real_call(other_increase).status_code == 404 &&
            ledger.Read(foreign.at("id")).at("limit_hours") == 24,
        "an admin-owned key changed another owner's experiment budget");
  return 0;
}
