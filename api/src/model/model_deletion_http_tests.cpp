#include <sqlite3.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "naim/api/http/routed_request.h"
#include "naim/api/mcp/mcp_tool_calls.h"
#include "naim/api/model/model_library_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/model/model_library_service.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"

namespace {

namespace fs = std::filesystem;
using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthSupportService;
using naim::controller::ModelLibraryHttpService;
using naim::controller::ModelLibraryHttpSupport;
using naim::controller::ModelLibraryService;
using naim::controller::ModelLibrarySupport;
using naim::controller::RoutedRequest;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("model_deletion_http_tests: " + message);
  }
}

// A controller database with a model library, saved training models and the
// keys of one administrator.
class Fixture final {
 public:
  Fixture() : folder_(fs::temp_directory_path() / ("naim-delete-" + std::to_string(getpid()))) {
    fs::remove_all(folder_);
    fs::create_directories(folder_ / "models");
    db = (folder_ / "controller.sqlite").string();
    store = std::make_unique<naim::ControllerStore>(db);
    store->Initialize();
    const auto owner = store->CreateBootstrapAdmin("owner");
    admin = auth_.CreateControllerSession(*store, owner.id, "web");
    login_link = "login-link-session";
    store->InsertAuthSession({.token_hash = naim::ComputeSha256Hex(login_link),
                              .user_id = owner.id,
                              .session_kind = "web",
                              .expires_at = "2099-01-01 00:00:00",
                              .login_link_id = 1});
    store->CreateRegistrationInvite(owner.id, "invite", "2099-01-01 00:00:00");
    const auto viewer_user = store->CreateInvitedUser("invite", "viewer");
    viewer = auth_.CreateControllerSession(*store, viewer_user.id, "web");
    for (const auto* scope : {"training", "all"}) {
      const auto issued = naim::controller::McpKeys(db).Issue(
          owner.id, {{"name", scope},
                     {"model", "Fixture"},
                     {"permissions", {{"models", {{"read", true}, {"manage", true}}},
                                      {"training", {{"read", true}, {"manage", true}}}}},
                     {"model_delete", scope}});
      (std::string(scope) == "all" ? general_key : training_key) = issued.at("secret");
    }
    naim::RegisteredHostRecord host;
    host.node_name = "store01";
    host.registration_state = "registered";
    host.storage_role_enabled = true;
    host.capabilities_json =
        R"({"storage_root":"/storage","runtime_capabilities":{"training_artifact_cleanup":1}})";
    store->UpsertRegisteredHost(host);
    // It creates the tables of the artifacts.
    const naim::controller::TrainingArtifactCleanup cleanup(*store);
  }
  ~Fixture() {
    store.reset();
    std::error_code error;
    fs::remove_all(folder_, error);
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  std::string AddFile(const std::string& name) const {
    const auto path = folder_ / "models" / (name + ".gguf");
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "fixture";
    return path.string();
  }

  // Saves a training model with one checked copy on the storage node.
  std::string AddTrained(char digit) const {
    const std::string sha(64, digit);
    const std::string path = "/storage/training/artifacts/v2/" + sha + "/payload";
    sqlite3* raw = nullptr;
    Expect(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "the database does not open");
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    naim::SqliteStatement version(
        raw, "INSERT INTO training_artifact_versions VALUES(?1,'model',?2,1)");
    version.BindText(1, sha);
    version.BindText(2, json{{"artifact_contract_version", 2},
                             {"sha256", sha},
                             {"kind", "model"},
                             {"format", "fixture"},
                             {"dependencies", json::array()},
                             {"size_bytes", 32},
                             {"file_count", 1}}
                            .dump());
    version.StepDone();
    naim::SqliteStatement replica(
        raw, "INSERT INTO training_artifact_replicas VALUES(?1,?1,'store01',?2,1,'ready')");
    replica.BindText(1, sha);
    replica.BindText(
        2, json{{"node_name", "store01"},
                {"path", path},
                {"manifest_path", "/storage/training/artifacts/manifests/" + sha + ".json"},
                {"manifest_sha256", sha},
                {"storage_publication", {{"node_name", "store01"}}}}
               .dump());
    replica.StepDone();
    SaveRun(std::string("run-") + digit, sha, path, 2);
    return "model-" + sha;
  }

  // Records a second copy of a saved model on another node.
  void AddReplica(const std::string& sha, const std::string& path) const {
    sqlite3* raw = nullptr;
    Expect(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "the database does not open");
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    naim::SqliteStatement replica(
        raw, "INSERT INTO training_artifact_replicas VALUES(?1,?2,'storage2',?3,1,'ready')");
    replica.BindText(1, sha + "-second");
    replica.BindText(2, sha);
    replica.BindText(3, json{{"node_name", "storage2"},
                             {"path", path},
                             {"manifest_sha256", sha},
                             {"storage_publication", {{"node_name", "storage2"}}}}
                            .dump());
    replica.StepDone();
  }

  void SetCleanupState(const std::string& plan, const std::string& state) const {
    sqlite3* raw = nullptr;
    Expect(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "the database does not open");
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    naim::SqliteStatement update(raw,
                                 "UPDATE training_artifact_cleanups SET state=?2 WHERE id=?1");
    update.BindText(1, plan);
    update.BindText(2, state);
    update.StepDone();
  }

  void HideRun(const std::string& id) const {
    auto run = store->LoadModelTrainingRun(id);
    auto payload = json::parse(run->payload_json);
    payload["hidden"] = true;
    run->payload_json = payload.dump();
    store->UpsertModelTrainingRun(*run);
  }

  void SaveRun(const std::string& run, const std::string& sha, const std::string& path,
               int contract_version) const {
    const json result{{"sha256", sha},
                      {"library_run_id", run},
                      {"model_path", path},
                      {"node_name", "store01"},
                      {"artifact_type", "model"},
                      {"artifact_contract_version", contract_version},
                      {"library_name", run}};
    const json save{{"key", "save"}, {"job_ids", json::array()}, {"result", result}};
    store->UpsertModelTrainingRun(
        {run, json{{"id", run},
                   {"graph", {{"nodes", json::array({{{"id", "save"}, {"type", "save_model"}}})}}},
                   {"stages", json::array({save})}}
                  .dump()});
  }

  HttpResponse Send(const std::string& method, const std::string& suffix, const json& body,
                    const std::string& session,
                    const std::map<std::string, std::string>& query = {}) const {
    HttpRequest request;
    request.query_params = query;
    request.method = method;
    request.path = "/api/v1/model-library" + suffix;
    request.headers = {{"x-naim-session-token", session}};
    request.body = body.is_null() ? "" : body.dump();
    return Dispatch(request);
  }
  HttpResponse Delete(const json& body,
                      const std::map<std::string, std::string>& query = {}) const {
    return Send("DELETE", "", body, admin, query);
  }

  // The answer of models.delete over MCP: {"status_code", "data"} or an error.
  json McpDelete(const std::string& key, const std::string& request_id, const json& body) const {
    naim::controller::McpToolCalls calls(
        db, [this](const HttpRequest& native) { return Dispatch(native); });
    const json arguments{{"operation", "models.delete"},
                         {"request_id", request_id},
                         {"arguments", {{"body", body}}}};
    const auto response = calls.Run(calls.Authenticate(key), "naim_apply", arguments, "");
    auto answer = json::parse(response.body);
    if (!answer.contains("status_code")) {
      answer["status_code"] = response.status_code;
    }
    return answer;
  }

  std::string IdOf(const std::string& path) const {
    const auto catalog = library_.BuildPayload(db);
    for (const auto& item : catalog.at("items")) {
      if (item.at("path") == path) {
        return item.at("id");
      }
    }
    throw std::runtime_error("model_deletion_http_tests: the catalog has no " + path);
  }

  std::size_t CleanupAssignments() const {
    return store->LoadHostAssignments("store01").size();
  }

  // A deletion runs in a thread of the service.
  static void WaitUntilGone(const std::string& path) {
    for (int attempt = 0; attempt < 400 && fs::exists(path); ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    Expect(!fs::exists(path), "the deletion leaves " + path);
  }
  void WaitForJobs() const {
    for (int attempt = 0; attempt < 400; ++attempt) {
      bool active = false;
      for (const auto& job : store->LoadModelLibraryDownloadJobs()) {
        active |= job.status == "queued" || job.status == "running";
      }
      if (!active) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    throw std::runtime_error("model_deletion_http_tests: a deletion does not end");
  }

  std::string db;
  std::unique_ptr<naim::ControllerStore> store;
  std::string admin;
  std::string viewer;
  // A session of the administrator that a login link made.
  std::string login_link;
  std::string training_key;
  std::string general_key;

 private:
  HttpResponse Dispatch(const HttpRequest& request) const {
    const auto response =
        ModelLibraryHttpService(ModelLibraryHttpSupport(library_))
            .HandleRequest(db, RoutedRequest(request));
    Expect(response.has_value(), "no route for " + request.path);
    return *response;
  }

  fs::path folder_;
  mutable AuthSupportService auth_;
  naim::controller::ControllerRequestSupport requests_;
  ModelLibraryService library_{
      ModelLibrarySupport(requests_), {.library_roots = {(folder_ / "models").string()}}, {}};
};

void TestModelIdAndPath(const Fixture& fixture) {
  const auto first = fixture.AddFile("first");
  const auto second = fixture.AddFile("second");
  const auto third = fixture.AddFile("third");

  const auto by_id = fixture.Delete({{"model_id", fixture.IdOf(first)}});
  Expect(by_id.status_code == 202, "model_id does not delete the model: " + by_id.body);
  Expect(json::parse(by_id.body).at("path") == first, "model_id deletes another model");
  Fixture::WaitUntilGone(first);

  const auto different =
      fixture.Delete({{"model_id", fixture.IdOf(second)}, {"path", third}});
  Expect(different.status_code == 400, "two different models are accepted: " + different.body);
  Expect(fs::exists(second) && fs::exists(third), "a refused request deletes a model");

  const auto same =
      fixture.Delete({{"model_id", fixture.IdOf(second)}, {"path", "/." + second}});
  Expect(same.status_code == 202, "the same model in both fields is refused: " + same.body);
  const auto by_path = fixture.Delete({{"path", third}});
  Expect(by_path.status_code == 202, "the path does not delete the model: " + by_path.body);
  const auto fourth = fixture.AddFile("fourth");
  const auto by_query = fixture.Delete(nullptr, {{"path", fourth}});
  Expect(by_query.status_code == 202, "the query does not delete the model: " + by_query.body);
  Fixture::WaitUntilGone(second);
  Fixture::WaitUntilGone(third);
  Fixture::WaitUntilGone(fourth);
  fixture.WaitForJobs();
}

void TestWrongRequests(const Fixture& fixture) {
  const auto kept = fixture.AddFile("kept");
  for (const json& body : {json(nullptr), json::object(), json{{"model_id", ""}},
                           json{{"model_id", 5}}, json{{"model_id", 5}, {"path", kept}},
                           json{{"model_id", ""}, {"path", kept}},
                           json{{"model_id", fixture.IdOf(kept)}, {"path", 5}}}) {
    const auto response = fixture.Delete(body);
    Expect(response.status_code == 400,
           body.dump() + " gives " + std::to_string(response.status_code));
  }
  const auto other = fixture.AddFile("other");
  for (const auto& [body, query] :
       {std::pair{json{{"model_id", ""}}, std::map<std::string, std::string>{{"path", kept}}},
        std::pair{json{{"model_id", fixture.IdOf(other)}},
                  std::map<std::string, std::string>{{"path", kept}}},
        std::pair{json{{"path", kept}},
                  std::map<std::string, std::string>{{"model_id", fixture.IdOf(other)}}}}) {
    const auto response = fixture.Delete(body, query);
    Expect(response.status_code == 400 && fs::exists(kept) && fs::exists(other),
           "a wrong query gives " + std::to_string(response.status_code));
  }
  const auto unknown = fixture.Delete({{"model_id", "model-unknown"}, {"path", kept}});
  Expect(unknown.status_code == 404, "an unknown model gives another answer: " + unknown.body);
  Expect(fs::exists(kept), "a wrong request deletes a model");
}

void TestTrainedModel(const Fixture& fixture) {
  const auto model = fixture.AddTrained('a');
  for (const auto& session : {std::string(), fixture.viewer, fixture.login_link}) {
    const auto refused = fixture.Send("DELETE", "", {{"model_id", model}}, session);
    Expect(refused.status_code == (session == fixture.viewer ? 422 : 403),
           "a caller without the right deletes a training model: " + refused.body);
  }
  Expect(fixture.CleanupAssignments() == 0, "a refused request deletes a training model");

  const auto response = fixture.Delete({{"model_id", model}});
  Expect(response.status_code == 202, "the training model is not deleted: " + response.body);
  const auto receipt = json::parse(response.body);
  Expect(receipt.at("run_id") == "run-a" && receipt.at("state") == "queued" &&
             fixture.CleanupAssignments() == 1,
         "the training model has no checked deletion: " + response.body);
  const auto status = fixture.Send("POST", "/deletion-status",
                                   {{"plan_id", receipt.at("plan_id")}, {"run_id", "run-a"}},
                                   fixture.admin);
  Expect(status.status_code == 200, "the owner cannot read the deletion: " + status.body);

  // Another run uses this model.
  const auto used = fixture.AddTrained('b');
  fixture.store->UpsertModelTrainingRun(
      {"consumer", json{{"id", "consumer"}, {"input", std::string(64, 'b')}}.dump()});
  const auto refused = fixture.Delete({{"model_id", used}});
  Expect(refused.status_code == 409 && json::parse(refused.body).at("code") ==
                                           "model_has_protected_or_unreleased_copies",
         "a used training model is deleted: " + refused.body);
  Expect(fixture.CleanupAssignments() == 1, "a used training model has a deletion");
}

// A path that names a recorded copy of a saved training model gets the same
// checks as its id.
void TestPathOfTrainedModel(const Fixture& fixture) {
  for (const char digit : {'7', '8', '9'}) {
    const auto model = fixture.AddTrained(digit);
    const std::string path = "/storage/training/artifacts/v2/" + std::string(64, digit) +
                             "/payload";
    const auto before = fixture.CleanupAssignments();
    for (const auto& session : {std::string(), fixture.viewer, fixture.login_link}) {
      const auto refused = fixture.Send("DELETE", "", {{"path", path}}, session);
      Expect(refused.status_code == (session == fixture.viewer ? 422 : 403),
             "a path deletes a training model without the right: " + refused.body);
    }
    Expect(fixture.CleanupAssignments() == before, "a refused path deletes a training model");
    // Three forms of the path, in the body and in the query.
    const auto deleted = digit == '7'   ? fixture.Delete({{"path", path}})
                         : digit == '8' ? fixture.Delete({{"path", "/." + path + "/"}})
                                        : fixture.Delete(nullptr, {{"path", path}});
    const auto receipt = json::parse(deleted.body);
    Expect(deleted.status_code == 202 &&
               receipt.value("run_id", std::string{}) == std::string("run-") + digit &&
               receipt.contains("plan_id") && receipt.contains("message") &&
               !receipt.contains("job") && fixture.CleanupAssignments() == before + 1,
           model + " has no checked deletion by its path: " + deleted.body);
  }
}

// A repeated request continues the plan, and a failed plan starts again.
void TestRepeatedDeletion(const Fixture& fixture) {
  const auto model = fixture.AddTrained('6');
  const std::string path = "/storage/training/artifacts/v2/" + std::string(64, '6') + "/payload";
  naim::ModelTrainingJobRecord job;
  job.id = "reader";
  job.status = "queued";
  job.base_model_path = path;
  fixture.store->UpsertModelTrainingJob(job);
  for (const json& body : {json{{"path", path}}, json{{"model_id", model}}}) {
    const auto used = fixture.Delete(body);
    Expect(used.status_code == 409 && json::parse(used.body).at("job_id") == "reader",
           "a model of an unfinished job is deleted: " + used.body);
  }
  job.status = "completed";
  fixture.store->UpsertModelTrainingJob(job);

  const auto first = json::parse(fixture.Delete({{"path", path}}).body);
  const auto count = fixture.CleanupAssignments();
  const auto repeat = [&](const std::string& what) {
    const auto response = fixture.Delete({{"path", path}});
    const auto receipt = json::parse(response.body);
    Expect(response.status_code == 202 && receipt.at("plan_id") == first.at("plan_id") &&
               receipt.at("run_id") == "run-6" && receipt.at("state") == "queued" &&
               fixture.CleanupAssignments() == count,
           what + " does not continue the plan: " + response.body);
  };
  repeat("a second request");
  const auto assignment = fixture.store->LoadHostAssignments("store01").back();
  fixture.store->UpdateHostAssignmentStatus(assignment.id, naim::HostAssignmentStatus::Failed,
                                            "the disk is offline");
  repeat("a request after a failure");
  // The Controller stopped before it gave the work to the node.
  fixture.SetCleanupState(first.at("plan_id"), "issuing");
  repeat("a request after a restart");
  const auto other = fixture.McpDelete(fixture.general_key, "other-owner", {{"model_id", model}});
  Expect(other.at("status_code") == 409 && other.dump().contains("Another person"),
         "another key does not get the reason: " + other.dump());
}

// The files of a saved training model in a folder of the model library. The
// scan of the library gives them another entry than the catalog of training.
void TestFilesOfTrainedModels(const Fixture& fixture) {
  const auto jobs = fixture.store->LoadModelLibraryDownloadJobs().size();
  const auto expect_refused = [&](const std::string& path, const std::string& what) {
    const auto response = fixture.Delete({{"path", path}});
    Expect(response.status_code == 409 &&
               json::parse(response.body).at("code") == "path_has_a_saved_training_model",
           what + " is deleted: " + response.body);
    const auto by_id = fixture.Delete({{"model_id", fixture.IdOf(path)}, {"path", path}});
    Expect(by_id.status_code == 409 || by_id.status_code == 422,
           "the id deletes " + what + ": " + by_id.body);
    Expect(fs::exists(path), "a refused request deletes " + what);
  };

  const auto old = fixture.AddFile("trained/old");
  fixture.SaveRun("run-old", std::string(64, 'e'), old, 1);
  expect_refused(old, "a saved model without an artifact record");

  const auto part = fixture.AddFile("trained/folder/part");
  fixture.SaveRun("run-part", std::string(64, 'f'), fs::path(part).parent_path().string(), 1);
  expect_refused(part, "a part of a saved model");

  const auto inner = fixture.AddFile("holder/inner");
  const auto holder = fs::path(inner).parent_path();
  std::ofstream(holder / "config.json") << "{}";
  fixture.SaveRun("run-inner", std::string(64, '1'), inner, 1);
  expect_refused(holder.string(), "a folder that holds a saved model");

  const auto first = fixture.AddFile("parts-00001-of-00002");
  const auto second = fixture.AddFile("parts-00002-of-00002");
  fixture.SaveRun("run-second-part", std::string(64, '2'), second, 1);
  expect_refused(first, "a model with a saved second part");

  const auto hidden = fixture.AddFile("hidden");
  fixture.SaveRun("run-hidden", std::string(64, '3'), hidden, 1);
  fixture.HideRun("run-hidden");
  expect_refused(hidden, "a saved model of a hidden run");

  // The saved path and the path in the library can have different links.
  const auto real = fixture.AddFile("real/linked");
  const auto folder = fs::path(real).parent_path();
  fs::create_directory_symlink(folder, folder.parent_path() / ".folder");
  fixture.SaveRun("run-folder", std::string(63, '0') + "1",
                  (folder.parent_path() / ".folder/linked.gguf").string(), 1);
  expect_refused(real, "a saved model in a linked folder");
  const auto file = fixture.AddFile("file");
  const auto link = fs::path(file).parent_path() / ".file";
  fs::create_symlink(file, link);
  fixture.SaveRun("run-link", std::string(63, '0') + "2", link.string(), 1);
  expect_refused(file, "the file of a saved link");

  const auto retained = fixture.AddFile("retained");
  fixture.store->UpsertControllerSetting(
      "model_library.retained_models",
      json::array({{{"sha256", std::string(64, '4')}, {"model_path", retained}}}).dump());
  expect_refused(retained, "a retained model");

  // The catalog shows one copy of an artifact, and this is another one.
  fixture.AddTrained('5');
  const auto copy = fixture.AddFile("copy");
  fixture.AddReplica(std::string(64, '5'), copy);
  const auto response = fixture.Delete({{"path", copy}});
  Expect(response.status_code == 409 && fs::exists(copy) &&
             json::parse(response.body).at("code") == "model_has_protected_or_unreleased_copies",
         "a second copy is deleted without a check: " + response.body);
  Expect(fixture.store->LoadModelLibraryDownloadJobs().size() == jobs,
         "a file of a saved model has a deletion job");
}

// Two saved copies of one model have the same id. The path selects the copy.
void TestCopies(const Fixture& fixture) {
  const auto model = fixture.AddTrained('d');
  const std::string second = "/storage/second-copy";
  // The library takes the path of an older result from the result.
  fixture.SaveRun("run-second", std::string(64, 'd'), second, 1);
  Expect(fixture.IdOf(second) == model, "the copies have different ids");
  for (const auto& path : {second, "/storage/training/artifacts/v2/" + std::string(64, 'd') +
                                       "/payload"}) {
    const auto response = fixture.Delete({{"model_id", model}, {"path", path}});
    Expect(response.status_code == 202 || response.status_code == 409,
           path + " is refused as another model: " + response.body);
  }
}

void TestMcp(const Fixture& fixture) {
  const auto file = fixture.AddFile("over-mcp");
  const auto file_id = fixture.IdOf(file);
  const auto trained = fixture.AddTrained('c');
  const auto before = fixture.CleanupAssignments();
  for (const auto& id : {file_id, trained}) {
    const auto refused =
        fixture.McpDelete(fixture.training_key, "refused-" + id, {{"model_id", id}});
    Expect(refused.at("status_code") == 403,
           "a key without general deletion deletes a model: " + refused.dump());
  }
  Expect(fs::exists(file) && fixture.CleanupAssignments() == before,
         "a refused MCP request deletes a model");

  const auto deleted = fixture.McpDelete(fixture.general_key, "file", {{"model_id", file_id}});
  Expect(deleted.at("status_code") == 202 && deleted.at("data").at("job").contains("id"),
         "MCP does not delete a model: " + deleted.dump());
  Fixture::WaitUntilGone(file);
  fixture.WaitForJobs();
  Expect(fixture.McpDelete(fixture.general_key, "file", {{"model_id", file_id}}) == deleted,
         "a repeated MCP request does not give the first answer");

  const auto receipt =
      fixture.McpDelete(fixture.general_key, "trained", {{"model_id", trained}});
  Expect(receipt.at("status_code") == 202 && receipt.at("data").at("run_id") == "run-c" &&
             receipt.at("data").contains("plan_id") &&
             fixture.CleanupAssignments() == before + 1,
         "MCP has no checked deletion of a training model: " + receipt.dump());
  // An empty id must not become a deletion by path.
  const auto kept = fixture.AddFile("kept-over-mcp");
  const auto empty =
      fixture.McpDelete(fixture.general_key, "empty", {{"model_id", ""}, {"path", kept}});
  Expect(empty.at("status_code") == 400 && fs::exists(kept),
         "MCP deletes a model by its path: " + empty.dump());
  const auto unknown =
      fixture.McpDelete(fixture.general_key, "unknown", {{"model_id", "model-unknown"}});
  Expect(unknown.at("status_code") == 404, "MCP deletes an unknown model: " + unknown.dump());
}

}  // namespace

int model_deletion_http_tests() {
  const Fixture fixture;
  TestModelIdAndPath(fixture);
  TestWrongRequests(fixture);
  TestTrainedModel(fixture);
  TestPathOfTrainedModel(fixture);
  TestRepeatedDeletion(fixture);
  TestFilesOfTrainedModels(fixture);
  TestMcp(fixture);
  TestCopies(fixture);
  return 0;
}
