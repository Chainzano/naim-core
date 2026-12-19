#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/api/mcp/mcp_operations.h"
#include "naim/api/mcp/mcp_tool_calls.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/training/training_budget.h"
#include "naim/operations/operation_input_schema.h"
#include "naim/operations/operation_registry.h"
#include "naim/operations/route_table.h"
#include "naim/state/sqlite_store.h"

namespace {

using namespace naim::controller;
using naim::HttpRequest;
using naim::HttpResponse;
using naim::McpRequestIdentity;
using naim::operations::Operation;
using naim::operations::OperationInputSchema;
using naim::operations::OperationRegistry;
using naim::operations::RouteTable;
using Json = nlohmann::json;

// One read and one change operation of each module with its own scopes.
struct ModuleSample {
  std::string module;
  std::string read;
  // Empty: the module has only read operations.
  std::string change;
  // true: each user can give the change right.
  bool open = false;
};
const std::vector<ModuleSample> kOwnModules{
    {"nodes", "nodes.health", "nodes.pool"},
    {"campus", "campus.read", "campus.rollouts.create"},
    {"chat", "chat.sessions.list", "chat.complete", true},
    {"delegation", "delegation.tasks.list", "delegation.tasks.create", true},
    {"scheduler", "scheduler.actions", "scheduler.tick"},
    {"knowledge-service", "knowledge.candidates", "knowledge.stop"},
    {"notifications", "notifications.email.read", ""},
};

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class Fixture final {
 public:
  Fixture()
      : directory_(std::filesystem::temp_directory_path() /
                   ("naim-mcp-modules-" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))),
        store_(Database(directory_)),
        keys_((store_.Initialize(), store_.db_path())),
        admin_(store_.CreateBootstrapAdmin("admin").id) {
    store_.CreateRegistrationInvite(admin_, "invite-user", "2099-01-01 00:00:00");
    user_ = store_.CreateInvitedUser("invite-user", "user").id;
  }
  ~Fixture() {
    std::error_code ignored;
    std::filesystem::remove_all(directory_, ignored);
  }

  std::string Key(int owner, const Json& permissions) {
    return keys_
        .Issue(owner, {{"name", "Test"}, {"model", "Test model"}, {"permissions", permissions}})
        .at("secret");
  }

  HttpResponse Call(const std::string& secret, const std::string& operation,
                    const Json& arguments = Json::object()) {
    const bool change = OperationRegistry::Find(operation)->apply;
    Json input{{"operation", operation}, {"arguments", arguments}};
    if (change) {
      input["request_id"] = "request-" + std::to_string(++requests_);
    }
    return Run(secret, change ? "naim_apply" : "naim_read", input);
  }
  HttpResponse Run(const std::string& secret, const std::string& tool, const Json& input) {
    last_ = [this, secret, tool, input] { return Send(secret, tool, input); };
    return last_();
  }
  // The last call again, with the same request ID.
  HttpResponse Repeat() { return last_(); }

  // The first value of the last row of a query.
  std::string Execute(const std::string& sql) {
    sqlite3* db = nullptr;
    Expect(sqlite3_open(store_.db_path().c_str(), &db) == SQLITE_OK, "cannot open the database");
    std::string value;
    const auto read = [](void* target, int, char** columns, char**) {
      *static_cast<std::string*>(target) = columns[0] == nullptr ? "" : columns[0];
      return 0;
    };
    const int result = sqlite3_exec(db, sql.c_str(), read, &value, nullptr);
    sqlite3_close(db);
    Expect(result == SQLITE_OK, "the statement failed: " + sql);
    return value;
  }

  naim::ControllerStore& store() { return store_; }
  McpKeys& keys() { return keys_; }
  int admin() const { return admin_; }
  int user() const { return user_; }
  // The last request that a handler got. Empty: no handler got the call.
  const std::string& sent() const { return sent_; }
  const std::optional<McpRequestIdentity>& identity() const { return identity_; }
  void Answer(Json answer) { answer_ = std::move(answer); }

 private:
  HttpResponse Send(const std::string& secret, const std::string& tool, const Json& input) {
    sent_.clear();
    McpToolCalls calls(store_.db_path(), [this](const HttpRequest& domain) {
      sent_ = domain.method + " " + domain.path;
      identity_ = domain.mcp_identity;
      return HttpResponse{200, "application/json", answer_.dump(), {}};
    });
    return calls.Run(calls.Authenticate(secret), tool, input, "");
  }

  static std::string Database(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    return (directory / "controller.sqlite").string();
  }

  std::filesystem::path directory_;
  naim::ControllerStore store_;
  McpKeys keys_;
  int admin_ = 0;
  int user_ = 0;
  int requests_ = 0;
  std::function<HttpResponse()> last_;
  Json answer_ = Json::object();
  std::string sent_;
  std::optional<McpRequestIdentity> identity_;
};

// A value with only the necessary fields of a schema.
Json Sample(const Json& schema) {
  if (schema.contains("enum")) {
    return schema.at("enum").at(0);
  }
  const auto type = schema.at("type").is_array() ? schema.at("type").at(0) : schema.at("type");
  if (type == "object") {
    Json value = Json::object();
    for (const std::string name : schema.value("required", Json::array())) {
      value[name] = Sample(schema.at("properties").at(name));
    }
    return value;
  }
  if (type == "array") {
    return Json::array();
  }
  if (type == "integer" || type == "number") {
    return schema.value("minimum", 1);
  }
  return type == "boolean" ? Json(true) : Json("sample");
}

Json SampleArguments(const Operation& operation) {
  return Sample(OperationInputSchema::ForMcp(operation));
}

void TestEachOperationHasItsModuleAndRoute() {
  const auto modules = McpKeys::Modules();
  std::set<std::string> used;
  for (const auto& operation : OperationRegistry::All()) {
    if (!operation.mcp_exclusion.empty()) {
      continue;
    }
    used.insert(operation.module);
    Expect(modules.contains(operation.module),
           operation.name + " has a module that a key cannot have");
    Expect(!operation.apply || !McpModuleManageScope(operation.module).empty(),
           operation.name + " changes data in a module that only reads");
    const auto request = McpOperationRequest(operation, SampleArguments(operation));
    const auto match = RouteTable::Instance().Match(request.method, request.path);
    Expect(match && std::ranges::find(match->route->operations, &operation) !=
                        match->route->operations.end(),
           "the request of " + operation.name + " goes to another route");
  }
  for (const auto& [module, label] : modules.items()) {
    Expect(used.contains(module), "the module " + module + " has no operation");
  }
}

void TestSchemaHasTheMcpFieldsOfTheOperation() {
  for (const auto& operation : OperationRegistry::All()) {
    if (!operation.mcp_exclusion.empty()) {
      continue;
    }
    const auto schema = McpOperationDescription(operation).at("input_schema");
    std::set<std::string> known{"query"};
    for (const auto& name : OperationInputSchema::PathArguments(operation.path)) {
      known.insert(name);
    }
    if (operation.body) {
      known.insert("body");
    }
    const auto check = [&](const Json& properties, const std::set<std::string>& names) {
      Expect(properties.size() == names.size(), operation.name + " does not show all its fields");
      for (const auto& [name, value] : properties.items()) {
        Expect(names.contains(name), operation.name + " does not know the field " + name);
      }
    };
    check(schema.at("properties"), known);
    if (operation.body) {
      std::set<std::string> fields;
      for (const auto& field : operation.fields) {
        if (field.mcp) {
          fields.insert(field.name);
        }
        Expect(!field.help.empty(), operation.name + " does not describe " + field.name);
      }
      if (operation.revision) {
        fields.insert("revision");
      }
      check(schema.at("properties").at("body").at("properties"), fields);
    }
    std::set<std::string> query;
    for (const auto& field : operation.query) {
      if (field.mcp) {
        query.insert(field.name);
      }
    }
    check(schema.at("properties").at("query").value("properties", Json::object()), query);
  }
}

void TestKeysThatExistGetNoNewModule() {
  Fixture test;
  // All rights that a key could have before the modules with their own scopes.
  Json old = Json::object();
  const auto modules = McpKeys::Modules();
  for (const auto& [module, label] : modules.items()) {
    if (!HasOwnMcpScopes(module)) {
      old[module] = {{"read", true}, {"manage", !McpModuleManageScope(module).empty()}};
    }
  }
  const auto secret = test.Key(test.admin(), old);
  const auto scopes = test.keys().Authenticate(secret).at("scopes");
  Expect(scopes == Json::array({"controller:read", "knowledge:read", "knowledge:write",
                                "model-library:write", "planes:write", "skills:write",
                                "training:write"}),
         "the scopes of the first modules changed: " + scopes.dump());
  for (const auto& sample : kOwnModules) {
    Expect(test.Call(secret, sample.read).status_code == 403 && test.sent().empty(),
           "a key that exists reads the new module " + sample.module);
    Expect(sample.change.empty() ||
               (test.Call(secret, sample.change).status_code == 403 && test.sent().empty()),
           "a key that exists changes the new module " + sample.module);
    Expect(!ServiceAccountScopes().contains(McpModuleReadScope(sample.module)) &&
               !ServiceAccountScopes().contains("mcp:" + sample.module + ":manage"),
           "a service account can have the scopes of " + sample.module);
  }
}

void TestRightsOfEachModule() {
  Fixture test;
  std::size_t own = 0;
  const auto modules = McpKeys::Modules();
  for (const auto& [module, label] : modules.items()) {
    own += HasOwnMcpScopes(module) ? 1 : 0;
  }
  Expect(own == kOwnModules.size(), "a module has no permission test");
  for (const auto& [module, read, change, open] : kOwnModules) {
    const auto arguments = [](const std::string& name) {
      return SampleArguments(*OperationRegistry::Find(name));
    };
    const auto reader = test.Key(test.user(), {{module, {{"read", true}}}});
    Expect(test.Call(reader, read, arguments(read)).status_code == 200 && !test.sent().empty(),
           "a read key must read " + module);
    Expect(test.identity() && test.identity()->owner_user_id == test.user(),
           module + " must get the owner of the key");
    const auto without = test.Key(test.admin(), {{"models", {{"read", true}}}});
    Expect(test.Call(without, read, arguments(read)).status_code == 403 && test.sent().empty(),
           "a key without the module must not read " + module);
    const Json manage{{module, {{"read", true}, {"manage", true}}}};
    const auto user_can_manage = [&] {
      try {
        test.Key(test.user(), manage);
        return true;
      } catch (const std::exception&) {
        return false;
      }
    }();
    Expect(user_can_manage == open, "wrong role for the change right of " + module);
    if (change.empty()) {
      continue;
    }
    Expect(test.Call(reader, change, arguments(change)).status_code == 403 && test.sent().empty(),
           "a read key must not change " + module);
    const auto manager = test.Key(test.admin(), manage);
    Expect(test.Call(manager, change, arguments(change)).status_code == 200 &&
               !test.sent().empty(),
           "a manage key must change " + module);
  }
}

// The role of the owner becomes lower after the issue of the key.
void TestOwnerLosesTheAdministratorRole() {
  Fixture test;
  Json all = Json::object();
  for (const auto& sample : kOwnModules) {
    all[sample.module] = {{"read", true}, {"manage", !sample.change.empty()}};
  }
  const auto secret = test.Key(test.admin(), all);
  const auto status = [&](const std::string& name) {
    return test.Call(secret, name, SampleArguments(*OperationRegistry::Find(name))).status_code;
  };
  for (const auto& sample : kOwnModules) {
    Expect(sample.change.empty() || status(sample.change) == 200,
           "the key of an administrator must change " + sample.module);
  }
  test.Execute("UPDATE users SET role='user' WHERE id=" + std::to_string(test.admin()));
  for (const auto& sample : kOwnModules) {
    Expect(status(sample.read) == 200, "the key must still read " + sample.module);
    Expect(sample.change.empty() ||
               (status(sample.change) == (sample.open ? 200 : 403) &&
                test.sent().empty() != sample.open),
           "the role of the owner must limit the key for " + sample.module);
  }
}

void TestFieldsThatMcpDoesNotOffer() {
  Fixture test;
  const auto secret = test.Key(
      test.admin(), {{"knowledge-service", {{"read", true}, {"manage", true}}},
                     {"planes", {{"read", true}, {"manage", true}}},
                     {"nodes", {{"read", true}}},
                     {"chat", {{"read", true}, {"manage", true}}}});
  const auto refuse = [&](const std::string& name, const std::string& place,
                          const std::string& field) {
    auto arguments = SampleArguments(*OperationRegistry::Find(name));
    arguments[place][field] = "sample";
    const auto response = test.Call(secret, name, arguments);
    Expect(response.status_code == 422 && test.sent().empty() &&
               response.body.contains("'" + field + "'"),
           name + " must refuse the field " + field + ": " + response.body);
  };
  refuse("knowledge.apply", "body", "image");
  refuse("knowledge.apply", "body", "endpoint_host");
  refuse("knowledge.elect", "body", "image");
  refuse("knowledge.candidates", "query", "refresh");
  refuse("planes.start", "query", "artifacts_root");
  refuse("planes.skills.update", "body", "allowed_effects");
  refuse("chat.complete", "body", "temprature");
  refuse("nodes.health", "query", "nod");
}

void TestChatReceiptHasNoAnswer() {
  Fixture test;
  const auto secret = test.Key(test.admin(), {{"chat", {{"read", true}, {"manage", true}}}});
  test.Answer({{"session", {{"id", "session-one"}}},
               {"choices", Json::array({{{"message", {{"content", "private answer"}}}}})}});
  const auto arguments = SampleArguments(*OperationRegistry::Find("chat.complete"));
  const auto first = test.Call(secret, "chat.complete", arguments);
  Expect(first.status_code == 200 && first.body.contains("private answer") && !test.sent().empty(),
         "the first call must give the answer");
  const auto repeated = test.Repeat();
  const auto receipt = Json::parse(repeated.body).at("data");
  Expect(repeated.status_code == 200 && test.sent().empty() &&
             !repeated.body.contains("private answer") &&
             receipt.at("session_id") == "session-one" && receipt.at("receipt_only") == true,
         "a repeated call must give the receipt and not the answer: " + repeated.body);
  const auto stored = test.Execute("SELECT group_concat(response_json) FROM mcp_requests");
  Expect(stored.contains("session-one") && !stored.contains("private answer"),
         "the database must keep no copy of the answer");
}

void TestReadOfAPlaneHidesCredentials() {
  Fixture test;
  const auto secret = test.Key(test.admin(), {{"planes", {{"read", true}}},
                                              {"nodes", {{"read", true}}}});
  test.Answer({{"desired_state",
                {{"plane_name", "demo"},
                 {"instances", Json::array({{{"name", "app"},
                                             {"environment", {{"API_TOKEN", "private-value"}}}}})},
                 {"runtime_token", "private-value"},
                 {"app", {{"env", {{"PASSWORD", "private-value"}}}}}}},
               {"desired_state_json", R"({"environment":{"KEY":"private-value"},"plane_name":"demo"})"}});
  for (const auto& operation : OperationRegistry::All()) {
    if (!operation.mcp_exclusion.empty() || operation.apply ||
        (operation.module != "planes" && operation.module != "nodes")) {
      continue;
    }
    const auto response = test.Call(secret, operation.name, SampleArguments(operation));
    Expect(response.status_code == 200 && response.body.contains("demo") &&
               !response.body.contains("private-value"),
           operation.name + " shows a credential of a plane: " + response.body);
  }
}

// A model finds each operation with small answers.
void TestDiscoveryOfAllOperations() {
  Fixture test;
  Json all = Json::object();
  const auto modules = McpKeys::Modules();
  for (const auto& [module, label] : modules.items()) {
    all[module] = {{"read", true}, {"manage", !McpModuleManageScope(module).empty()}};
  }
  const auto secret = test.Key(test.admin(), all);
  const auto key = test.keys().Authenticate(secret);
  constexpr std::size_t kSmall = 64 * 1024;
  std::size_t allowed = 0;
  std::size_t largest = 0;
  for (const auto& operation : OperationRegistry::All()) {
    if (!McpOperationAllowed(key, operation)) {
      continue;
    }
    ++allowed;
    const auto described = test.Run(secret, "naim_describe", {{"operation", operation.name}});
    const auto items = Json::parse(described.body).at("data").at("operations");
    largest = std::max(largest, described.body.size());
    Expect(described.status_code == 200 && described.body.size() < kSmall && items.size() == 1 &&
               items[0].contains("input_schema"),
           "cannot describe " + operation.name);
  }
  std::set<std::string> found;
  for (Json offset = 0; !offset.is_null();) {
    const auto page =
        test.Run(secret, "naim_discover", {{"options", {{"limit", 100}, {"offset", offset}}}});
    largest = std::max(largest, page.body.size());
    Expect(page.status_code == 200 && page.body.size() < kSmall,
           "a page of operations is too large: " + std::to_string(page.body.size()));
    const auto answer = Json::parse(page.body);
    for (const auto& item : answer.at("data").at("operations")) {
      found.insert(item.at("id"));
    }
    offset = answer.at("pages").at(0).at("next_offset");
  }
  Expect(found.size() == allowed && allowed > 100,
         "the pages do not show all operations: " + std::to_string(found.size()));
  std::cout << "discovery: " << allowed << " operations, the largest answer has " << largest
            << " bytes\n";
}

void TestDeletionPolicy() {
  Fixture test;
  auto key = test.keys().Authenticate(
      test.Key(test.admin(), {{"models", {{"read", true}, {"manage", true}}},
                              {"training", {{"read", true}, {"manage", true}}}}));
  const std::map<std::string, std::vector<bool>> permitted{
      {"none", {false, false}}, {"training", {false, true}}, {"all", {true, true}}};
  for (const auto& [policy, expected] : permitted) {
    key["model_delete"] = policy;
    Expect(McpOperationAllowed(key, *OperationRegistry::Find("models.jobs.delete")) ==
                   expected[0] &&
               McpOperationAllowed(key, *OperationRegistry::Find("training.jobs.delete")) ==
                   expected[1],
           "the deletion of jobs ignores the policy " + policy);
  }
}

void TestTrainingDataOfOtherUsers() {
  Fixture test;
  // The owner is an administrator. Without the rule, the key sees all data.
  const Json all{{"training", {{"read", true}, {"manage", true}}}};
  const auto secret = test.Key(test.admin(), all);
  const auto add_run = [&](const std::string& id, int owner) {
    const Json stage{{"key", "fit"}, {"job_ids", Json::array({id + "-job"})}};
    test.store().UpsertModelTrainingRun(
        {id, Json{{"id", id}, {"operator", {{"user_id", owner}}}, {"stages", Json::array({stage})}}
                 .dump()});
  };
  add_run("own", test.admin());
  add_run("foreign", test.user());
  test.store().SaveModelTrainingJobOwner("own-free-job", test.admin());
  test.store().SaveModelTrainingJobOwner("foreign-free-job", test.user());
  // The run decides about its jobs, not the owner in the list of the jobs.
  test.store().SaveModelTrainingJobOwner("foreign-job", test.admin());

  for (const auto* id : {"own-job", "own-free-job"}) {
    Expect(test.Call(secret, "training.jobs.read", {{"id", id}}).status_code == 200,
           std::string("a key must read the job ") + id);
  }
  for (const auto* id : {"foreign-job", "foreign-free-job", "unknown-job"}) {
    for (const auto* operation : {"training.jobs.read", "training.jobs.stop", "training.jobs.hide"}) {
      Expect(test.Call(secret, operation, {{"id", id}}).status_code == 404 && test.sent().empty(),
             std::string(operation) + " must not find the job " + id);
    }
  }
  Json jobs = Json::array();
  for (const auto* id : {"own-job", "foreign-job", "own-free-job", "foreign-free-job"}) {
    jobs.push_back({{"id", id}});
  }
  test.Answer({{"jobs", jobs}});
  const auto listed =
      Json::parse(test.Call(secret, "training.jobs.list").body).at("data").at("jobs");
  Expect(listed.size() == 2 && listed[0].at("id") == "own-job" &&
             listed[1].at("id") == "own-free-job",
         "the list must have only the jobs of the owner: " + listed.dump());

  test.Answer(Json::object());
  const auto compare = [&](const Json& ids) {
    return test.Call(secret, "training.runs.compare", {{"body", {{"run_ids", ids}}}}).status_code;
  };
  Expect(compare({"own", "own"}) == 200, "a key must compare the runs of its owner");
  Expect(compare({"own", "foreign"}) == 404 && test.sent().empty(),
         "a key must not compare the run of another user");
  for (const auto* operation : {"training.run.hide", "training.run.snapshot"}) {
    Expect(test.Call(secret, operation, {{"id", "foreign"}}).status_code == 404 &&
               test.sent().empty(),
           std::string(operation) + " must not find the run of another user");
  }

  TrainingBudgetLedger ledger(test.store().db_path());
  const auto own = ledger.Create("Own", 1, test.admin(), test.admin());
  const auto foreign = ledger.Create("Foreign", 1, test.user(), test.user());
  test.Answer({{"budgets", ledger.List(test.admin(), true)}});
  const auto budgets =
      Json::parse(test.Call(secret, "training.budgets.list").body).at("data").at("budgets");
  Expect(budgets.size() == 1 && budgets[0].at("id") == own.at("id"),
         "the list must have only the budgets of the owner");
  Expect(test.Call(secret, "training.budget.history", {{"id", foreign.at("id")}}).status_code ==
             404,
         "a key must not read the budget of another user");
  const auto create = [&](const std::string& owner) {
    return test
        .Call(secret, "training.budget.create",
              {{"body", {{"name", "New"}, {"limit_hours", 1}, {"owner_username", owner}}}})
        .status_code;
  };
  Expect(create("admin") == 200, "a key must create a budget for its owner");
  Expect(create("user") != 200 && test.sent().empty(),
         "a key must not create a budget for another user");
}

}  // namespace

int mcp_module_tests() {
  TestEachOperationHasItsModuleAndRoute();
  TestSchemaHasTheMcpFieldsOfTheOperation();
  TestKeysThatExistGetNoNewModule();
  TestRightsOfEachModule();
  TestOwnerLosesTheAdministratorRole();
  TestFieldsThatMcpDoesNotOffer();
  TestChatReceiptHasNoAnswer();
  TestReadOfAPlaneHidesCredentials();
  TestDiscoveryOfAllOperations();
  TestDeletionPolicy();
  TestTrainingDataOfOtherUsers();
  std::cout << "mcp_module_tests passed\n";
  return 0;
}
