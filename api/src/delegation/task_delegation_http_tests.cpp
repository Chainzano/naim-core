#include "naim/api/delegation/task_delegation_http.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

int task_delegation_http_tests() {
  using namespace naim::controller;
  using Json = nlohmann::json;
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-task-adapter-" +
                     naim::ComputeSha256Hex(naim::RandomTokenBase64(12)));
  std::filesystem::create_directories(root);
  struct Cleanup {
    std::filesystem::path root;
    ~Cleanup() { std::filesystem::remove_all(root); }
  } cleanup{root};
  const auto database = (root / "controller.sqlite").string();
  naim::ControllerStore store(database);
  store.Initialize();
  const auto admin =
      store.CreateBootstrapAdmin("fixture-owner");
  const auto session =
      AuthSupportService().CreateControllerSession(store, admin.id, "web");
  McpKeys keys(database);
  const auto issued = keys.Issue(
      admin.id,
      {{"name", "Local computation"},
       {"model", "Fixture executor"},
       {"gpu_limit_hours", 0.25},
       {"permissions", {{"training", {{"read", true}, {"manage", true}}}}}});
  const auto key = issued.at("key").at("id").get<std::string>();
  naim::RegisteredHostRecord host;
  host.node_name = "compute";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.last_heartbeat_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertRegisteredHost(host);
  Json profile = {
      {"operation", "worker.run"},
      {"runtime", "fixture-worker"},
      {"backend", "cpu"},
      {"platform", "linux/amd64"},
      {"slots", 1},
      {"memory_bytes", 4096},
      {"allowed_user_ids", Json::array({admin.id})},
      {"driver", "training-workflow"},
      {"admission_nodes", Json::array({"compute"})},
      {"executor_user_id", admin.id},
      {"executor_key_id", key},
      {"input_schema",
       {{"type", "object"},
        {"additionalProperties", false},
        {"required", Json::array({"text"})},
        {"properties", {{"text", {{"type", "string"}, {"maxLength", 100}}}}}}},
      {"input_bindings", {{"text", "/graph/nodes/0/settings/text"}}},
      {"request_template",
       {{"gpu_budget_hours", 0.25},
        {"operator_username", "discarded-template-name"},
        {"graph",
         {{"nodes", Json::array({{{"id", "work"},
                                  {"type", "runtime.fixture.work"},
                                  {"settings", {{"node_name", "compute"}}}}})},
          {"edges", Json::array()}}}}}};
  TaskDelegationHttp http(database);
  const auto call = [&](const std::string &method, const std::string &suffix,
                        const Json &body = Json::object()) {
    HttpRequest request;
    request.method = method;
    request.path = "/api/v1/delegation" + suffix;
    request.body = body.dump();
    request.headers = {{"x-naim-session-token", session},
                       {"content-type", "application/json"}};
    const auto response = http.Handle(RoutedRequest(request));
    check(response.has_value(), "task route did not match");
    return *response;
  };
  check(call("PUT", "/executors", Json::array({profile})).status_code == 200,
        "valid computation profile was refused");
  auto invalid = profile;
  invalid["input_bindings"]["text"] = "/graph/nodes/0/type";
  check(call("PUT", "/executors", Json::array({invalid})).status_code != 200,
        "task input could replace its approved operation");
  invalid = profile;
  invalid["backend"] = "vulkan";
  check(call("PUT", "/executors", Json::array({invalid})).status_code != 200,
        "Vulkan admitted a Training workflow executor");
  store.UpsertControllerSetting("delegation.executor-profiles",
                                Json::array({invalid}).dump());
  check(call("GET", "/executors").status_code != 200,
        "a stored Vulkan Training profile bypassed current validation");
  store.UpsertControllerSetting("delegation.executor-profiles",
                                Json::array({profile}).dump());
  std::atomic<int> drafts{0}, stops{0};
  std::atomic<bool> wait_for_capacity{false}, stopped{false};
  Json draft_input;
  std::string draft_id;
  http.SetLocalRequest([&](const HttpRequest &request) {
    check(request.mcp_identity &&
              request.mcp_identity->owner_user_id == admin.id &&
              request.mcp_identity->key_id == key,
          "local execution lost its actual account");
    check(request.headers.size() == 1 &&
              request.headers.contains("content-type"),
          "caller credentials reached the computation service");
    Json result;
    if (request.path == "/api/v1/training/drafts") {
      draft_id = "draft-fixture-" + std::to_string(++drafts);
      draft_input = Json::parse(request.body);
      result = {{"draft", {{"id", draft_id}, {"revision", 1}}}};
    } else if (request.path.ends_with("/stop")) {
      ++stops;
      stopped = true;
      result = Json::object();
    } else {
      const std::string run = "wf-" + draft_id.substr(6) + "-r1";
      Json state = {
          {"id", run},
          {"status", stopped             ? "stopped"
                     : wait_for_capacity ? "running"
                                         : "completed"},
          {"stages",
           Json::array(
               {{{"result",
                  {{"outputs",
                    {{"data",
                      {{"artifact_id", "artifact-fixture"},
                       {"kind", "dataset"},
                       {"path", "/private/receiver-only"},
                       {"credentials", "fixture-private-value"}}}}}}}}})}};
      if (wait_for_capacity && !stopped)
        state["stages"][0]["resource_wait"] = {{"message", "No free GPU."}};
      result = {{"run", state}};
    }
    return HttpResponse{200, "application/json", result.dump(), {}};
  });
  const auto submit = [&](const std::string &id) {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const Json task = {{"id", id},
                       {"operation", "worker.run"},
                       {"requirements", {{"backend", "cpu"}}},
                       {"input", {{"text", "bounded input"}}},
                       {"deadline_ms", now + 30000}};
    check(call("POST", "/tasks", task).status_code == 202,
          "task admission failed");
    for (int step = 0; step < 2000; ++step) {
      const auto state = Json::parse(call("GET", "/tasks/" + id).body);
      if (state.at("phase") != "running" && state.at("phase") != "reserved")
        return state;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    throw std::runtime_error("local computation did not finish");
  };
  const auto completed = submit("completed");
  check(completed.at("phase") == "completed", "computation did not complete");
  check(draft_input.at("graph").at("nodes")[0].at("settings").at("text") ==
                "bounded input" &&
            !draft_input.contains("operator_username") &&
            draft_input.at("gpu_budget_hours").get<double>() > 0 &&
            draft_input.at("gpu_budget_hours").get<double>() <= 30.0 / 3600,
        "local template or bounded budget was replaced");
  check(completed.at("result").at("outputs")[0].at("artifact_id") ==
                "artifact-fixture" &&
            completed.dump().find("receiver-only") == std::string::npos &&
            completed.dump().find("fixture-private-value") == std::string::npos,
        "computation returned receiver paths or credentials");
  wait_for_capacity = true;
  const auto refused = submit("no-queue");
  check(refused.at("phase") == "failed" && stops == 1 &&
            refused.at("result").at("error").at("code") == "no_capacity",
        "computation waited for unavailable resources");
  keys.Update(key,
              {{"revision", keys.Read(key).at("revision")}, {"revoked", true}});
  check(submit("revoked").at("phase") == "failed" && drafts == 2,
        "revoked local executor key could start work");
  return 0;
}
