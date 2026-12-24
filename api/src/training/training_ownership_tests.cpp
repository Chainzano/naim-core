#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/api/http/controller_http_router.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/training/training_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthSupportService;
using naim::controller::InteractionHttpService;
using naim::controller::InteractionHttpSupport;

namespace fs = std::filesystem;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Sends requests through the router with one caller per access class.
class TrainingOwnershipFixture final {
 public:
  TrainingOwnershipFixture()
      : root_(fs::temp_directory_path() /
              ("naim-training-access-" +
               naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12))),
        store_(Prepare(root_)),
        training_(request_support_, {}),
        interaction_(InteractionHttpSupport(runtime_, policy_, interaction_runtime_,
                                            naim::test::kDefaultSettings.control)),
        router_(store_.db_path(), (root_ / "artifacts").string(), false, auth_, interaction_,
                health_, {}, Handlers(training_), naim::test::kDefaultSettings, Deps()) {
    store_.Initialize();
    const auto admin = store_.CreateBootstrapAdmin("admin");
    SignIn("admin", admin.id);
    owner_id_ = Invite(admin.id, "owner", true);
    Invite(admin.id, "other", true);
    Invite(admin.id, "viewer", false);
    AddKey("owner_write", owner_id_, R"(["controller:read","training:write"])");
    AddKey("owner_read", owner_id_, R"(["controller:read"])");
    AddKey("system_write", 0, R"(["controller:read","training:write"])");
  }
  ~TrainingOwnershipFixture() {
    std::error_code ignored;
    fs::remove_all(root_, ignored);
  }

  HttpResponse Send(const std::string& caller, const std::string& method,
                    const std::string& path, const json& body = json::object()) {
    HttpRequest request;
    request.method = method;
    request.path = "/api/v1/training/" + path;
    request.body = body.dump();
    request.headers["content-type"] = "application/json";
    if (caller.starts_with("naim_key_")) {
      request.headers["authorization"] = "Bearer " + caller;
    } else if (!caller.empty()) {
      request.headers["cookie"] = "naim.sid=" + caller;
    }
    return router_.HandleRequest(request);
  }
  int Status(const std::string& caller, const std::string& method, const std::string& path,
             const json& body = json::object()) {
    return Send(caller, method, path, body).status_code;
  }

  // A stopped one-stage run. Zero: the run has no recorded owner.
  void AddRun(const std::string& id, int owner, const std::string& job = "") {
    json run{{"id", id},
             {"output_name", id},
             {"control", "stopped"},
             {"created_at", "2026-01-01 00:00:00"},
             {"updated_at", "2026-01-01 00:00:00"},
             {"stages", json::array({{{"key", "check"},
                                      {"label", "Check"},
                                      {"manual", job.empty()},
                                      {"manual_status", "stopped"},
                                      {"job_ids", job.empty() ? json::array()
                                                              : json::array({job})}}})}};
    if (owner > 0) {
      run["operator"] = {{"user_id", owner}};
    }
    store_.UpsertModelTrainingRun({id, run.dump()});
  }
  void AddJob(const std::string& id, int owner) {
    naim::ModelTrainingJobRecord job;
    job.id = id;
    job.status = "stopped";
    job.created_at = job.updated_at = "2026-01-01 00:00:00";
    job.progress_store_path = (root_ / id).string();
    store_.UpsertModelTrainingJob(job);
    if (owner > 0) {
      store_.SaveModelTrainingJobOwner(id, owner);
    }
  }
  int owner_id() const { return owner_id_; }
  naim::ControllerStore& store() { return store_; }

 private:
  static std::string Prepare(const fs::path& root) {
    fs::create_directories(root);
    return (root / "controller.sqlite").string();
  }
  static std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> Handlers(
      naim::controller::TrainingService& training) {
    std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> handlers;
    handlers.push_back(std::make_unique<naim::controller::TrainingHttpRouteHandler>(
        training, naim::test::kDefaultSettings));
    return handlers;
  }
  static naim::controller::ControllerHttpRouter::Deps Deps() {
    naim::controller::ControllerHttpRouter::Deps deps;
    deps.build_json_response = [](int status, const json& payload,
                                  const std::map<std::string, std::string>& headers) {
      HttpResponse response;
      response.status_code = status;
      response.content_type = "application/json";
      response.body = payload.dump();
      response.headers = headers;
      return response;
    };
    return deps;
  }
  void SignIn(const std::string& name, int user_id) {
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex(name);
    session.user_id = user_id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store_.InsertAuthSession(session);
  }
  int Invite(int admin, const std::string& name, bool training) {
    store_.CreateRegistrationInvite(admin, "invite-" + name, "2099-01-01 00:00:00");
    const auto user = store_.CreateInvitedUser("invite-" + name, name);
    if (training) {
      store_.SetTrainingOperator(user.id, true);
    }
    SignIn(name, user.id);
    return user.id;
  }
  void AddKey(const std::string& name, int owner, const std::string& scopes) {
    naim::ServiceAccountRecord account;
    account.id = "id-" + name;
    account.name = name;
    account.token_hash = naim::ComputeSha256Hex("naim_key_" + name);
    account.owner_user_id = owner;
    account.scopes_json = scopes;
    account.expires_at = "2099-01-01 00:00:00";
    store_.InsertServiceAccount(account);
  }

  fs::path root_;
  naim::ControllerStore store_;
  AuthSupportService auth_;
  naim::controller::ControllerRequestSupport request_support_;
  naim::controller::TrainingService training_;
  naim::controller::ControllerRuntimeSupportService runtime_;
  naim::controller::DesiredStatePolicyService policy_;
  naim::controller::InteractionRuntimeSupportService interaction_runtime_;
  InteractionHttpService interaction_;
  naim::controller::ControllerHealthService health_;
  naim::controller::ControllerHttpRouter router_;
  int owner_id_ = 0;
};

// The caller classes and their access to a record of the user "owner".
const std::vector<std::pair<std::string, int>> kRefusedCallers{
    {"other", 403},  {"viewer", 403},
    {"", 401},       {"naim_key_owner_read", 403},
    {"naim_key_system_write", 403}};
const std::vector<std::string> kAllowedCallers{"owner", "admin", "naim_key_owner_write"};

void TestRunChanges() {
  TrainingOwnershipFixture test;
  test.AddRun("run", test.owner_id());
  const std::vector<std::pair<std::string, std::string>> changes{
      {"POST", "runs/run/stop"},
      {"POST", "runs/run/resume"},
      {"POST", "runs/run/hide"},
      {"POST", "runs/run/fail"},
      {"PATCH", "runs/run"},
      {"PATCH", "runs/run/stages/check"},
      {"PUT", "runs/run/notifications"},
      {"POST", "runs/run/blocks/check/recover"},
      {"POST", "runs/run/cleanup/plan"},
      {"POST", "runs/run/storage/execute"},
      {"DELETE", "runs/run"}};
  for (const auto& [method, path] : changes) {
    for (const auto& [caller, status] : kRefusedCallers) {
      const auto before = test.store().LoadModelTrainingRun("run")->payload_json;
      Expect(test.Status(caller, method, path) == status,
             method + " " + path + " must refuse the caller " + caller);
      Expect(test.store().LoadModelTrainingRun("run")->payload_json == before,
             "a refused change must not change the run");
    }
  }
  const auto refused = test.Send("other", "POST", "runs/run/stop");
  Expect(json::parse(refused.body).at("error") ==
             json{{"code", "error"},
                  {"message", "Only the owner of this training run or an administrator "
                              "can change it."}},
         "the refusal has the error shape of the budget routes");
  for (const auto& caller : kAllowedCallers) {
    Expect(test.Status(caller, "PATCH", "runs/run", {{"output_name", "by " + caller}}) == 200,
           "the run can be renamed by " + caller);
    Expect(test.Status(caller, "PATCH", "runs/run/stages/check",
                       {{"status", "stopped"}}) == 200,
           "the stage can be updated by " + caller);
    Expect(test.Status(caller, "POST", "runs/run/stop") == 200,
           "the run can be stopped by " + caller);
  }
  Expect(test.Status("other", "POST", "runs/missing/stop") == 404,
         "a missing run stays a missing run");
  for (const std::string caller : {"owner", "other", "admin", "viewer", "naim_key_owner_read"}) {
    const auto read = test.Send(caller, "GET", "runs/run");
    Expect(read.status_code == 200 &&
               json::parse(read.body).at("run").at("owner_user_id") == test.owner_id(),
           "a run can be read by " + caller);
  }
  std::cout << "ok: training-run-owner" << '\n';
}

void TestRuntimeOverrides() {
  TrainingOwnershipFixture test;
  for (const auto* caller : {"owner", "naim_key_owner_write"}) {
    const json defaults{{"node_name", "worker"}, {"dataset_source", "/data/train.jsonl"},
                        {"training_config", {{"training_image", ""}, {"gpu_budget_path", ""},
                                             {"trust_remote_code", false}}}};
    Expect(test.Status(caller, "POST", "datasets/inspect", defaults) == 202,
           "empty runtime options must preserve node defaults");
    for (const auto* route : {"jobs", "datasets/inspect"}) {
      for (const auto& config : {json{{"training_image", "custom-runtime"}},
                                 json{{"gpu_budget_path", "custom-budget"}},
                                 json{{"trust_remote_code", true}}}) {
        const json request{{"node_name", "worker"}, {"training_config", config}};
        Expect(test.Status(caller, "POST", route, request) == 403,
               "a training writer cannot override runtime policy");
      }
    }
  }
}

void TestJobChanges() {
  TrainingOwnershipFixture test;
  const std::vector<std::pair<std::string, std::string>> changes{
      {"POST", "/stop"}, {"POST", "/resume"}, {"POST", "/hide"}, {"DELETE", ""}};
  test.AddJob("job", test.owner_id());
  for (const auto& [method, action] : changes) {
    for (const auto& [caller, status] : kRefusedCallers) {
      Expect(test.Status(caller, method, "jobs/job" + action) == status,
             method + " jobs/job" + action + " must refuse the caller " + caller);
    }
  }
  const auto job = test.store().LoadModelTrainingJob("job");
  Expect(job && !job->hidden && job->status == "stopped",
         "a refused change must not change the job");
  for (const auto& caller : kAllowedCallers) {
    Expect(test.Status(caller, "POST", "jobs/job/hide") == 200,
           "the job can be hidden by " + caller);
    Expect(test.Status(caller, "DELETE", "jobs/job") == 200,
           "the job can be deleted by " + caller);
    Expect(test.store().LoadModelTrainingJobOwner("job") == 0,
           "the owner is deleted with the job");
    test.AddJob("job", test.owner_id());
  }
  // The run of a stage controls the job.
  test.AddJob("member", 0);
  test.AddRun("run", test.owner_id(), "member");
  Expect(test.Status("other", "POST", "jobs/member/stop") == 403 &&
             test.Status("owner", "POST", "jobs/member/stop") == 409,
         "the run owner controls the jobs of the run");
  std::cout << "ok: training-job-owner" << '\n';
}

void TestRunCannotTakeJob() {
  TrainingOwnershipFixture test;
  test.AddJob("job", test.owner_id());
  test.AddRun("planned", test.owner_id(), "planned-job");
  const auto run = [](bool reused) {
    return json{{"output_name", "Taken"},
                {"stages", json::array({{{"key", "stage"},
                                         {"label", "Stage"},
                                         {"reused", reused},
                                         {"job_ids", json::array({"job"})}}})}};
  };
  Expect(test.Status("other", "POST", "runs", run(false)) == 403,
         "a run cannot take the job of another operator");
  Expect(test.Status("other", "POST", "runs", run(true)) == 409,
         "a reused stage only reads a job");
  const auto created = test.Send("other", "POST", "runs",
                                 {{"id", "mine"},
                                  {"output_name", "Mine"},
                                  {"stages", json::array({{{"key", "stage"},
                                                           {"label", "Stage"}}})}});
  Expect(created.status_code == 201, "an operator registers a run");
  Expect(test.Status("other", "PATCH", "runs/mine/stages/stage", {{"job_id", "job"}}) == 403,
         "a stage cannot take the job of another operator");
  Expect(test.Status("other", "PATCH", "runs/mine/stages/stage", {{"job_id", " job\n"}}) == 403,
         "white space does not hide the job of another operator");
  Expect(test.Status("other", "POST", "jobs", {{"id", " planned-job "}}) == 403,
         "white space does not hide the run of another operator");
  Expect(test.Status("other", "POST", "jobs", {{"id", "planned-job"}}) == 403,
         "a job cannot join the run of another operator");
  Expect(test.Status("owner", "POST", "runs", run(false)) == 201,
         "an operator adds an own job to a run");
  std::cout << "ok: training-run-job-transfer" << '\n';
}

// A release action can name a finished run as its source.
void TestReleaseSource() {
  TrainingOwnershipFixture test;
  test.AddRun("source", test.owner_id());
  const json release{
      {"output_name", "Release"},
      {"graph",
       {{"nodes", json::array({{{"id", "release"},
                                {"type", "release_workspaces"},
                                {"settings",
                                 {{"enabled", true},
                                  {"options", {{"source_run", "source"}}}}}}})},
        {"edges", json::array()}}}};
  const std::string refusal =
      "Only the owner of the source Training run or an administrator can release "
      "its workspaces.";
  const std::vector<std::pair<std::string, bool>> callers{
      {"owner", true},
      {"admin", true},
      {"naim_key_owner_write", true},
      {"other", false},
      {"naim_key_system_write", false}};
  for (const auto& [caller, allowed] : callers) {
    const auto draft =
        json::parse(test.Send(caller, "POST", "drafts", release).body).at("draft");
    const auto answer =
        test.Send(caller, "POST", "drafts/" + draft.at("id").get<std::string>() + "/validate",
                  {{"revision", draft.at("revision")}});
    const bool refused = answer.body.find(refusal) != std::string::npos;
    Expect(answer.status_code == 200 && refused != allowed,
           "the release source check of " + caller + ": " + answer.body);
  }
  std::cout << "ok: training-release-source" << '\n';
}

// A key with only the training:write scope has no read access.
void TestWriteOnlyKey() {
  TrainingOwnershipFixture test;
  const std::string key = "naim_key_system_write";
  test.AddRun("run", 0);
  auto job = naim::ModelTrainingJobRecord{};
  job.id = "job";
  job.status = "stopped";
  job.node_name = "worker";
  job.created_at = job.updated_at = "2026-01-01 00:00:00";
  job.training_config_json = R"({"gpu_lease_id":"lease"})";
  test.store().UpsertModelTrainingJob(job);
  Expect(test.Status(key, "POST", "jobs/job/resume") == 409,
         "a resume by a write key reaches the job rules");
  Expect(test.Status(key, "POST", "runs/run/snapshot") == 405,
         "a write key gets the method error of a run");
  Expect(test.Status(key, "POST", "runs/absent/stop") == 404,
         "a write key gets the error of an absent run");
  Expect(test.Status(key, "POST", "drafts/absent/validate") == 404,
         "a write key gets the error of an absent draft");
  std::cout << "ok: training-write-only-key" << '\n';
}

void TestRegisteredOwner() {
  TrainingOwnershipFixture test;
  const json body{{"output_name", "Registered"},
                  {"stages", json::array({{{"key", "stage"}, {"label", "Stage"}}})}};
  const auto create = [&](const std::string& caller, const std::string& id) {
    auto run = body;
    run["id"] = id;
    Expect(test.Status(caller, "POST", "runs", run) == 201, caller + " registers a run");
  };
  create("owner", "by-owner");
  create("naim_key_owner_write", "by-key");
  create("naim_key_system_write", "by-system");
  for (const std::string id : {"by-owner", "by-key"}) {
    Expect(test.Status("other", "POST", "runs/" + id + "/stop") == 403 &&
               test.Status("naim_key_system_write", "POST", "runs/" + id + "/stop") == 403 &&
               test.Status("owner", "POST", "runs/" + id + "/stop") == 200 &&
               test.Status("naim_key_owner_write", "POST", "runs/" + id + "/resume") == 200,
           "the user of the session or key owns " + id);
  }
  test.AddRun("legacy", 0);
  test.AddJob("legacy-job", 0);
  for (const std::string path : {"runs/by-system/hide", "runs/legacy/hide", "jobs/legacy-job/hide"}) {
    Expect(test.Status("owner", "POST", path) == 403,
           "an operator cannot change the installation record " + path);
  }
  Expect(test.Status("naim_key_system_write", "POST", "runs/by-system/stop") == 200 &&
             test.Status("naim_key_system_write", "POST", "runs/legacy/hide") == 200 &&
             test.Status("naim_key_system_write", "POST", "jobs/legacy-job/hide") == 200 &&
             test.Status("admin", "POST", "runs/by-system/hide") == 200,
         "an installation key and an administrator control installation records");
  std::cout << "ok: training-registered-owner" << '\n';
}

void TestCredentialProfiles() {
  TrainingOwnershipFixture test;
  test.store().UpsertControllerSetting(
      "training.credentials.v1",
      json::array({{{"id", "private"},
                    {"label", "Private"},
                    {"node_name", "node"},
                    {"kind", "huggingface"},
                    {"source_scope", "owner/"},
                    {"endpoint_url", ""},
                    {"key_fingerprint", "fingerprint"},
                    {"updated_at", "2026-01-01 00:00:00"},
                    {"sealed_profile", "sealed-canary"}}})
          .dump());
  const auto visible = [&](const std::string& caller) {
    const auto resources = test.Send(caller, "GET", "resources");
    Expect(resources.status_code == 200, "Training resources stay readable");
    Expect(!resources.body.contains("sealed-canary"), "the sealed profile stays in the store");
    return json::parse(resources.body).at("credential_profiles").size();
  };
  for (const std::string caller : {"owner", "other", "admin", "naim_key_owner_write",
                                   "naim_key_system_write"}) {
    const auto list = test.Send(caller, "GET", "credentials");
    Expect(list.status_code == 200 && !list.body.contains("sealed-canary") &&
               json::parse(list.body).at("profiles").size() == 1 && visible(caller) == 1,
           "credential profiles are listed for " + caller);
  }
  for (const std::string caller : {"viewer", "naim_key_owner_read"}) {
    Expect(test.Status(caller, "GET", "credentials") == 403 && visible(caller) == 0,
           "credential profiles are not listed for " + caller);
  }
  Expect(test.Status("", "GET", "credentials") == 401, "the list needs a login");
  std::cout << "ok: training-credential-list" << '\n';
}

}  // namespace

int training_ownership_tests() {
  TestRunChanges();
  TestRuntimeOverrides();
  TestJobChanges();
  TestRunCannotTakeJob();
  TestReleaseSource();
  TestRegisteredOwner();
  TestWriteOnlyKey();
  TestCredentialProfiles();
  return 0;
}
