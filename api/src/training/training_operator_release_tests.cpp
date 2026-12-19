#include "naim/api/training/training_run_storage_http_service.h"
#include "default_settings.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_storage_lifecycle.h"
#include "naim/runtime/training_workspace_policy.h"
#include "naim/security/crypto_utils.h"
#include <chrono>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <vector>

namespace {
using Json = nlohmann::json;
using naim::HostAssignmentStatus;
using naim::HttpRequest;
using naim::HttpResponse;
using naim::McpRequestIdentity;
using naim::controller::TrainingArtifacts;
using naim::controller::TrainingStorageLifecycle;

const std::string RunId = "source-run";
const std::string Sha(64, '1'), ManifestSha(64, '2');
const std::string ConnectionError =
    "attempt 3/3 exhausted: canonical storage verification failed after 3 "
    "attempts: failed to connect to peer endpoint: http://storage [attempt "
    "2/3 failed: A container still uses this workspace.]";

void Check(bool value, const std::string &message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class Function>
void Rejects(Function function, const std::string &message) {
  bool rejected = false;
  try {
    function();
  } catch (const std::exception &) {
    rejected = true;
  }
  Check(rejected, message);
}

// Each fixture has its own database. Automatic maintenance runs once per
// minute for each database path.
struct Fixture {
  std::filesystem::path directory;
  naim::ControllerStore store;
  naim::RegisteredHostRecord compute;
  naim::UserRecord admin;
  Json run;

  Fixture()
      : directory(MakeDirectory()),
        store((directory / "controller.sqlite").string()) {
    store.Initialize();
    admin = store.CreateBootstrapAdmin("admin");
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex("operator-release-web");
    session.user_id = admin.id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
    naim::RegisteredHostRecord storage;
    storage.node_name = "store01";
    storage.registration_state = "registered";
    storage.storage_role_enabled = true;
    storage.capabilities_json = R"({"storage_root":"/storage"})";
    store.UpsertRegisteredHost(storage);
    compute = storage;
    compute.node_name = "compute";
    compute.storage_role_enabled = false;
    SetInspection(1);
    AddJob("done", "completed", Published("done", "completed"),
           HostAssignmentStatus::Applied);
    TrainingArtifacts(store).RegisterJob("done", "Saved fixture");
    run = {{"id", RunId},
           {"control", "stopped"},
           {"operator", {{"user_id", admin.id}}},
           {"graph", {{"nodes", Json::array()}, {"edges", Json::array()}}},
           {"stages", Json::array({{{"key", "train"},
                                    {"manual_status", "completed"},
                                    {"job_ids", Json::array({"done"})}}})}};
    SaveRun();
    sqlite3 *raw = nullptr;
    Check(sqlite3_open(store.db_path().c_str(), &raw) == SQLITE_OK,
          "lease database unavailable");
    const int leased = sqlite3_exec(
        raw,
        "CREATE TABLE IF NOT EXISTS training_execution_lease(id INTEGER "
        "PRIMARY KEY,owner TEXT,expires INTEGER);"
        "INSERT OR REPLACE INTO training_execution_lease "
        "VALUES(1,'lease',CAST(strftime('%s','now') AS INTEGER)+600)",
        nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    Check(leased == SQLITE_OK, "lease could not be recorded");
  }
  ~Fixture() {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  }
  static std::filesystem::path MakeDirectory() {
    const auto path =
        std::filesystem::temp_directory_path() /
        ("naim-operator-release-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
    return path;
  }
  static std::string Root(const std::string &id) {
    return "/compute/training/workflows/" + RunId + "/" + id;
  }
  void SetInspection(int version) {
    compute.capabilities_json = Json{
        {"storage_root", "/compute"},
        {"runtime_capabilities",
         {{"training_workspace_release", 1},
          {"training_workspace_inspection",
           version}}}}.dump();
    store.UpsertRegisteredHost(compute);
  }
  void SaveRun() { store.UpsertModelTrainingRun({RunId, run.dump()}); }
  void AddToRun(const std::string &id) {
    run["stages"][0]["job_ids"].push_back(id);
    SaveRun();
  }
  static Json Published(const std::string &id, const std::string &status) {
    const Json publication = {
        {"type", "files-v2"},
        {"status", "verified"},
        {"node_name", "store01"},
        {"payload_kind", "directory"},
        {"payload_relative_path", "training/artifacts/v2/" + Sha + "/payload"},
        {"manifest_relative_path",
         "training/artifacts/manifests/" + ManifestSha + ".json"},
        {"manifest_sha256", ManifestSha},
        {"size_bytes", 4},
        {"file_count", 1}};
    return {{"status", status},
            {"outputs",
             {{"model",
               {{"artifact_contract_version", 2},
                {"sha256", Sha},
                {"kind", "model"},
                {"format", "fixture-v2"},
                {"dependencies", Json::array()},
                {"size_bytes", 4},
                {"file_count", 1},
                {"path_kind", "directory"},
                {"path", Root(id) + "/model"},
                {"manifest_path", Root(id) + "/manifests/model.json"},
                {"manifest_relative_path", "manifests/model.json"},
                {"manifest_sha256", ManifestSha},
                {"storage_publication", publication}}}}},
            {"storage_publication",
             {{"type", "files-v2"},
              {"status", "verified"},
              {"node_name", "store01"},
              {"report_relative_path",
               "training/workflows/" + RunId + "/" + id + "/report.json"},
              {"report_sha256", std::string(64, '3')}}}};
  }
  int AddJob(const std::string &id, const std::string &status, Json report,
             HostAssignmentStatus assignment_status) {
    const Json operation = {
        {"id", "train"},
        {"category", "train"},
        {"resources", {{"gpu", false}}},
        {"outputs", Json::array({{{"key", "model"}, {"type", "model"}}})}};
    naim::ModelTrainingJobRecord job;
    job.id = id;
    job.status = status;
    job.node_name = "compute";
    job.output_name = "Saved fixture";
    job.output_root = Root(id);
    job.training_config_json =
        Json{{"executor_manifest",
              {{"id", "fixture"},
               {"version", "1"},
               {"operations", Json::array({operation})}}},
             {"executor_operation", "train"},
             {"executor_inputs", {{"model", {{"sha256", Sha}}}}},
             {"gpu_ids", Json::array()},
             {"storage_publication",
              {{"format", "files-v2"}, {"node_name", "store01"}}}}
            .dump();
    store.UpsertModelTrainingJob(job);
    naim::HostAssignment assignment;
    assignment.node_name = "compute";
    assignment.plane_name = "training:" + id;
    assignment.assignment_type = "model-training-run";
    for (const auto &previous : store.LoadHostAssignments(
             "compute", std::nullopt, assignment.plane_name))
      assignment.desired_generation = std::max(assignment.desired_generation,
                                               previous.desired_generation + 1);
    assignment.desired_state_json = Json{{"job_id", id}}.dump();
    const int assignment_id = store.EnsureHostAssignment(assignment);
    report["job_id"] = report.value("job_id", id);
    report["assignment_id"] = assignment_id;
    store.UpdateHostAssignmentStatus(assignment_id,
                                     HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(assignment_id,
                                       Json{{"report", report}}.dump());
    store.UpdateHostAssignmentStatus(assignment_id, assignment_status);
    return assignment_id;
  }
  static Json ManualStop() {
    auto report = Published("manual", "stopped");
    report["stop_reason"] = "operator_stop";
    report["result_finalization"] = {{"status", "verified"}};
    return report;
  }
  static Json NotStarted() {
    return {{"status", "failed"},
            {"compute_status", "stopped"},
            {"stop_reason", "operator_stop"},
            {"checkpoints", Json::array()},
            {"storage_publication", {{"status", "failed"}}}};
  }
  void AddManual(Json report = ManualStop()) {
    AddJob("manual", "stopped", std::move(report),
           HostAssignmentStatus::Applied);
    TrainingArtifacts(store).RegisterJob("manual", "Saved fixture");
    AddToRun("manual");
  }
  void AddNotStarted() {
    AddJob("not-started", "failed", NotStarted(), HostAssignmentStatus::Failed);
    AddToRun("not-started");
  }
  std::vector<naim::HostAssignment> Releases(const std::string &job = {}) {
    std::vector<naim::HostAssignment> result;
    for (const auto &assignment : store.LoadHostAssignments("compute"))
      if (assignment.assignment_type == "model-training-workspace-release" &&
          (job.empty() ||
           assignment.plane_name == "training-storage-release:" + job))
        result.push_back(assignment);
    return result;
  }
  void Fail(int id, const std::string &message) {
    store.UpdateHostAssignmentStatus(id, HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentStatus(id, HostAssignmentStatus::Failed, message);
  }
  Json Choice(const std::string &job) {
    for (const auto &item :
         TrainingStorageLifecycle(store, naim::test::kDefaultSettings.control.training)
             .Retention(run))
      if (item.at("job_id") == job)
        return item.value("operator_choice", Json());
    return nullptr;
  }
  static Json Inventory(Json unpublished = Json::array(), bool started = true) {
    return {{"started", started},
            {"unpublished", unpublished},
            {"files_sha256", naim::ComputeSha256Hex(unpublished.dump())}};
  }
  // The test answers as the worker. No files exist on the compute path.
  Json FinishInspection(const std::string &job, const Json &inventory) {
    const auto queued =
        TrainingStorageLifecycle(store, naim::test::kDefaultSettings.control.training)
            .Inspect(run, job);
    Check(queued.at("state") == "inspecting",
          "an inspection did not wait for its worker");
    const int id = queued.at("inspection_id").get<int>();
    const auto assignment = store.LoadHostAssignment(id);
    const auto request = Json::parse(assignment->desired_state_json);
    Check(assignment->assignment_type == "model-training-control" &&
              request.at("action") == "inspect_workspace" &&
              request.at("output_root") == Root(job),
          "an inspection could start a different worker action");
    store.UpdateHostAssignmentStatus(id, HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(
        id, Json{{"probe",
                  {{"job_id", job},
                   {"assignment_id", request.at("assignment_id")},
                   {"inventory", inventory}}}}
                .dump());
    store.UpdateHostAssignmentStatus(id, HostAssignmentStatus::Applied);
    return Choice(job);
  }
  static Json Approval(const Json &choice) {
    return {{"job_id", choice.at("job_id")},
            {"release_key", choice.at("release_key")},
            {"accept_file_removal", true},
            {"accept_cache_removal", true}};
  }
  Json ActivePlan() {
    const auto id =
        store.LoadControllerSetting("training.storage.active." + RunId);
    Check(id.has_value(), "the run has no active cleanup plan");
    return Json::parse(
        *store.LoadControllerSetting("training.storage.plan." + *id));
  }
  void SavePlan(const Json &plan) {
    store.UpsertControllerSetting("training.storage.plan." +
                                      plan.at("id").get<std::string>(),
                                  plan.dump());
  }
  HttpRequest Request(const std::string &method, const std::string &action,
                      const Json &body = Json::object()) {
    HttpRequest request;
    request.method = method;
    request.path = "/api/v1/training/runs/" + RunId + "/storage/" + action;
    request.body = body.dump();
    request.headers["content-type"] = "application/json";
    request.headers["cookie"] = "naim.sid=operator-release-web";
    return request;
  }
  HttpResponse Send(const HttpRequest &request) {
    const auto response = naim::controller::TrainingRunStorageHttpService(
                              naim::test::kDefaultSettings.control.training)
                              .TryHandle(store.db_path(), naim::controller::RoutedRequest(request));
    Check(response.has_value(), "the storage route did not respond");
    return *response;
  }
};

void AutomaticCleanupKeepsOperatorWork() {
  Fixture test;
  test.AddManual();
  test.AddNotStarted();
  TrainingArtifacts artifacts(test.store);
  for (const auto *job : {"manual", "not-started"}) {
    Check(!artifacts.CanRetireWorkspace(job),
          std::string("automatic rules accepted ") + job);
    Rejects([&] { artifacts.PreviewWorkspaceRelease(job); },
            std::string("a normal preview accepted ") + job);
    Rejects([&] { artifacts.RetireWorkspace(job, "lease"); },
            std::string("a normal release accepted ") + job);
  }
  test.FinishInspection("manual", Fixture::Inventory());
  test.FinishInspection("not-started",
                        Fixture::Inventory(Json::array(), false));
  // The first pass queues a plan. The next passes send its releases.
  for (int pass = 0; pass < 4; ++pass)
    TrainingStorageLifecycle(test.store, naim::test::kDefaultSettings.control.training)
        .Pump("lease");
  Check(test.Releases("done").size() == 1,
        "automatic cleanup did not run in this test");
  Check(test.Releases().size() == 1,
        "an inspection let automatic cleanup release operator work");
  for (const auto *job : {"manual", "not-started"})
    Check(artifacts.WorkspaceReleaseState(job).empty(),
          "automatic cleanup recorded an operator release");
}

void AutomaticCleanupDoesNotRetryRecordedRelease() {
  Fixture test;
  TrainingArtifacts artifacts(test.store);
  const auto plan = artifacts.RetireWorkspace("done", "lease");
  naim::HostAssignment failed;
  failed.node_name = "compute";
  failed.plane_name = "training-storage-release:done";
  failed.assignment_type = "model-training-workspace-release";
  failed.desired_generation = 1;
  failed.desired_state_json = Json{{"plan", plan}}.dump();
  // The old container is gone. No saved plan exists, so its id is new.
  test.Fail(test.store.EnsureHostAssignment(failed),
            "attempt 3/3 exhausted: A container still uses this workspace.");
  TrainingStorageLifecycle lifecycle(test.store, naim::test::kDefaultSettings.control.training);
  const auto stuck = artifacts.StuckWorkspaceReleases();
  Check(stuck.size() == 1 && stuck[0].at("job_id") == "done" &&
            stuck[0].at("message").get<std::string>().find("container") !=
                std::string::npos,
        "a stuck release was not shown with its exact error");
  Check(lifecycle.Preview(test.run, test.admin.id, "").at("state") == "preview",
        "the combined test needs a new preview");
  for (int pass = 0; pass < 4; ++pass)
    lifecycle.Pump("lease");
  Check(test.Releases().size() == 1 && !test.store.LoadControllerSetting(
                                           "training.storage.active." + RunId),
        "a new plan id automatically retried a recorded release");
  Check(lifecycle.Retention(test.run).at(0).at("release").at("stuck") == true,
        "the run did not show its stuck release");
  const auto preview = lifecycle.Preview(test.run, test.admin.id, "");
  lifecycle.Execute(RunId, preview.at("id"), test.admin.id, "", true);
  lifecycle.Pump("lease");
  Check(test.Releases().size() == 2 &&
            artifacts.StuckWorkspaceReleases().empty(),
        "an operator could not retry a recorded release");
}

void OnlyExplicitConnectionFailuresRetry() {
  struct Case {
    bool explicit_request;
    std::string message;
    bool retries;
  };
  for (const auto &item : std::vector<Case>{
           {true, ConnectionError, true},
           {false, ConnectionError, false},
           {true,
            "attempt 3/3 exhausted: A container still uses this "
            "workspace. [attempt 2/3 failed: failed to connect to peer]",
            false},
           {true, "A canonical storage file changed.", false},
           {true, "claimed assignment lease expired after exhausted attempts",
            false}}) {
    Fixture test;
    TrainingStorageLifecycle lifecycle(test.store, naim::test::kDefaultSettings.control.training);
    const auto preview = lifecycle.Preview(test.run, test.admin.id, "");
    lifecycle.Execute(RunId, preview.at("id"), test.admin.id, "",
                      item.explicit_request);
    lifecycle.Pump("lease");
    for (int attempt = 1; attempt <= 3; ++attempt) {
      auto releases = test.Releases("done");
      if (!item.retries && attempt > 1)
        break;
      Check(releases.size() == static_cast<std::size_t>(attempt),
            "a connection retry did not use one new assignment");
      test.Fail(releases.back().id, item.message);
      lifecycle.Pump("lease");
      lifecycle.Pump("lease");
      Check(test.Releases("done").size() == releases.size(),
            "a release retried without a wait");
      auto plan = test.ActivePlan();
      if (!item.retries || attempt == 3) {
        Check(plan.at("state") == "failed" &&
                  !plan.at("items")[0].contains("retry_at"),
              "a release did not stop at its limit: " + item.message);
        break;
      }
      plan["items"][0]["retry_at"] = 1;
      test.SavePlan(plan);
      lifecycle.Pump("lease"); // Select the next generation.
      lifecycle.Pump("lease"); // Queue it.
    }
    Check(test.Releases("done").size() == (item.retries ? 3U : 1U),
          "the retry count was incorrect: " + item.message);
    lifecycle.Pump("lease");
    Check(test.Releases("done").size() == (item.retries ? 3U : 1U),
          "a stopped release continued to retry");
  }
  Fixture test;
  TrainingStorageLifecycle lifecycle(test.store, naim::test::kDefaultSettings.control.training);
  const auto preview = lifecycle.Preview(test.run, test.admin.id, "");
  lifecycle.Execute(RunId, preview.at("id"), test.admin.id, "", true);
  lifecycle.Pump("lease");
  test.Fail(test.Releases("done").back().id, ConnectionError);
  lifecycle.Pump("lease");
  lifecycle.Cancel(RunId, preview.at("id"), test.admin.id, "");
  auto plan = test.ActivePlan();
  plan["items"][0]["retry_at"] = 1;
  test.SavePlan(plan);
  lifecycle.Pump("lease");
  lifecycle.Pump("lease");
  Check(test.Releases("done").size() == 1,
        "a cancelled release continued its connection retries");
}

void ManualStopNeedsExactApproval() {
  Fixture test;
  test.AddManual();
  TrainingArtifacts artifacts(test.store);
  TrainingStorageLifecycle lifecycle(test.store, naim::test::kDefaultSettings.control.training);
  Check(artifacts.OperatorReleaseKind("manual") == "manual_stop" &&
            artifacts.OperatorReleaseKind("done").empty(),
        "the operator release type was incorrect");
  auto choice = test.Choice("manual");
  Check(choice.at("state") == "inspection_required" &&
            !choice.contains("release_key"),
        "manual work could be approved without an inspection");
  Rejects(
      [&] {
        lifecycle.ReleaseApproved(test.run,
                                  {{"job_id", "manual"},
                                   {"release_key", std::string(64, 'a')},
                                   {"accept_file_removal", true},
                                   {"accept_cache_removal", true}},
                                  test.admin.id);
      },
      "manual work was released before its inspection");
  const auto checkpoint = Json::array({{{"path", "native/checkpoint-20000"},
                                        {"files", 5},
                                        {"size_bytes", 3763000000}}});
  choice = test.FinishInspection("manual", Fixture::Inventory(checkpoint));
  Check(choice.at("state") == "approval_required" &&
            choice.at("inventory").at("unpublished") == checkpoint &&
            choice.at("effects").size() == 3,
        "the operator did not get the full list and effects");
  for (const auto *field : {"accept_file_removal", "accept_cache_removal"}) {
    for (const auto &value : Json::array({false, nullptr, "true", 1})) {
      auto approval = Fixture::Approval(choice);
      approval[field] = value;
      Rejects(
          [&] { lifecycle.ReleaseApproved(test.run, approval, test.admin.id); },
          std::string("a release did not need ") + field);
    }
  }
  auto wrong = Fixture::Approval(choice);
  wrong["release_key"] = std::string(64, 'a');
  Rejects([&] { lifecycle.ReleaseApproved(test.run, wrong, test.admin.id); },
          "an unrelated key approved the release");
  wrong = Fixture::Approval(choice);
  wrong["job_id"] = "done";
  Rejects([&] { lifecycle.ReleaseApproved(test.run, wrong, test.admin.id); },
          "an approval released a different job");
  auto other_run = test.run;
  other_run["id"] = "other-run";
  other_run["stages"] = Json::array();
  Rejects(
      [&] {
        lifecycle.ReleaseApproved(other_run, Fixture::Approval(choice),
                                  test.admin.id);
      },
      "a different run approved the release");

  // A new list makes the earlier approval invalid.
  const auto old_approval = Fixture::Approval(choice);
  auto changed = checkpoint;
  changed.push_back(
      {{"path", "native/checkpoint-30000"}, {"files", 1}, {"size_bytes", 10}});
  choice = test.FinishInspection("manual", Fixture::Inventory(changed));
  Check(choice.at("release_key") != old_approval.at("release_key"),
        "a new checkpoint did not change the approval key");
  Rejects(
      [&] { lifecycle.ReleaseApproved(test.run, old_approval, test.admin.id); },
      "an old approval accepted a new checkpoint");

  // Active work blocks the choice, also after its inspection.
  naim::ModelTrainingJobRecord consumer;
  consumer.id = "consumer";
  consumer.node_name = "compute";
  consumer.status = "queued";
  consumer.training_config_json = "{}";
  consumer.base_model_path = Fixture::Root("manual") + "/model";
  consumer.output_root = Fixture::Root("consumer");
  test.store.UpsertModelTrainingJob(consumer);
  Check(test.Choice("manual").at("state") == "blocked",
        "an active consumer did not block the operator choice");
  Rejects(
      [&] {
        lifecycle.ReleaseApproved(test.run, Fixture::Approval(choice),
                                  test.admin.id);
      },
      "approved files were released during active use");
  consumer.status = "completed";
  test.store.UpsertModelTrainingJob(consumer);
  test.SetInspection(0);
  Check(test.Choice("manual").at("state") == "blocked",
        "an old worker could receive an operator release");
  test.SetInspection(1);
  Check(test.Releases().empty() &&
            artifacts.WorkspaceReleaseState("manual").empty(),
        "a rejected approval started a release");

  const auto plan = lifecycle.ReleaseApproved(
      test.run, Fixture::Approval(choice), test.admin.id);
  Check(plan.at("items").size() == 1 && plan.at("state") == "queued" &&
            plan.at("owner_user_id") == test.admin.id,
        "the approval included a different workspace");
  lifecycle.Pump("lease");
  const auto releases = test.Releases("manual");
  Check(releases.size() == 1, "the approved release was not queued once");
  auto released = Json::parse(releases[0].desired_state_json).at("plan");
  Check(released.at("copies").size() == 1 &&
            released.at("copies")[0].at("manifest_path") ==
                Fixture::Root("manual") + "/manifests/model.json",
        "the worker could not check the published file manifest");
  Check(released.at("operator_release").at("inventory") ==
                choice.at("inventory") &&
            released.at("release_key") == choice.at("release_key"),
        "the worker plan lost the approved file list");
  released.erase("release_key");
  Check(choice.at("release_key") != naim::ComputeSha256Hex(released.dump()),
        "an older worker could accept an operator release");
  // A failed file comparison needs a new operator decision.
  test.Fail(releases[0].id,
            "The workspace differs from the list that the operator approved.");
  lifecycle.Pump("lease");
  lifecycle.Pump("lease");
  Check(test.Releases("manual").size() == 1 &&
            test.ActivePlan().at("state") == "failed",
        "a changed workspace was released again automatically");
  Check(test.Choice("manual").is_null() &&
            artifacts.StuckWorkspaceReleases().size() == 1,
        "a failed operator release was hidden or approved twice");
}

void ManualStopNeedsVerifiedResults() {
  for (const auto *field : {"storage_publication", "result_finalization",
                            "stop_reason", "job_id"}) {
    Fixture test;
    auto report = Fixture::ManualStop();
    if (std::string(field) == "stop_reason")
      report[field] = "other";
    else if (std::string(field) == "job_id")
      report[field] = "different-job";
    else
      report[field]["status"] = "failed";
    test.AddJob("manual", "stopped", report, HostAssignmentStatus::Applied);
    test.AddToRun("manual");
    Check(TrainingArtifacts(test.store).OperatorReleaseKind("manual").empty() &&
              test.Choice("manual").is_null(),
          std::string("manual work did not need a valid ") + field);
    Rejects(
        [&] {
          TrainingStorageLifecycle(test.store, naim::test::kDefaultSettings.control.training)
              .Inspect(test.run, "manual");
        },
        "ineligible work could start an operator inspection");
  }
}

void NotStartedNeedsWorkerProof() {
  for (const auto &[field, value] : std::vector<std::pair<std::string, Json>>{
           {"executor_id", "fixture"},
           {"compute_status", "failed"},
           {"stop_reason", "time_limit"},
           {"checkpoints", Json::array({{{"path", "checkpoint"}}})},
           {"checkpoint_recovery", {{"status", "failed"}}},
           {"outputs", {{"model", Json::object()}}}}) {
    Fixture test;
    auto report = Fixture::NotStarted();
    report[field] = value;
    test.AddJob("not-started", "failed", report, HostAssignmentStatus::Failed);
    Check(TrainingArtifacts(test.store)
              .OperatorReleaseKind("not-started")
              .empty(),
          "a started or unclear attempt was accepted: " + field);
  }
  Fixture test;
  test.AddNotStarted();
  const auto files =
      Json::array({{{"path", "native"}, {"files", 1}, {"size_bytes", 1}}});
  for (const auto &inventory :
       {Fixture::Inventory(Json::array(), true),
        Fixture::Inventory(files, false), Fixture::Inventory(files, true)}) {
    const auto choice = test.FinishInspection("not-started", inventory);
    Check(choice.at("state") == "blocked" && !choice.contains("release_key"),
          "possible Training files did not block the operator choice");
  }
  const auto choice = test.FinishInspection(
      "not-started", Fixture::Inventory(Json::array(), false));
  Check(choice.at("state") == "approval_required",
        "worker proof did not permit an operator choice");
  auto approval = Fixture::Approval(choice);
  approval.erase("accept_cache_removal");
  TrainingStorageLifecycle lifecycle(test.store, naim::test::kDefaultSettings.control.training);
  Rejects([&] { lifecycle.ReleaseApproved(test.run, approval, test.admin.id); },
          "unstarted work was released without approval");
  for (int pass = 0; pass < 4; ++pass)
    lifecycle.Pump("lease");
  Check(test.Releases("done").size() == 1 &&
            test.Releases("not-started").empty(),
        "unstarted work was released automatically");
  // The automatic pass can release only the completed job. Stop that plan.
  lifecycle.Cancel(RunId, test.ActivePlan().at("id"), test.admin.id, "");
  lifecycle.ReleaseApproved(test.run, Fixture::Approval(choice), test.admin.id);
  lifecycle.Pump("lease");
  Check(test.Releases("not-started").size() == 1,
        "approved unstarted work was not released");
}

void ExactReasonsDoNotChangeSavedPlans() {
  Fixture test;
  test.AddManual();
  test.AddNotStarted();
  test.AddJob("failed", "failed",
              {{"status", "failed"}, {"executor_id", "fixture"}},
              HostAssignmentStatus::Failed);
  test.AddToRun("failed");
  const auto normal =
      TrainingArtifacts(test.store).PreviewWorkspaceRelease("done");
  Check(!normal.at("copies").empty(), "the normal release had no test copy");
  for (const auto &copy : normal.at("copies"))
    Check(!copy.contains("manifest_path"),
          "a new field changed the id of a normal release");
  TrainingStorageLifecycle lifecycle(test.store, naim::test::kDefaultSettings.control.training);
  const auto plan = lifecycle.Preview(test.run, test.admin.id, "");
  const auto saved = *test.store.LoadControllerSetting(
      "training.storage.plan." + plan.at("id").get<std::string>());
  const std::string old_reason =
      "Keep unfinished work or work without checked recovery state.";
  Check(plan.at("retained").size() == 3, "the test plan kept other work");
  for (const auto &item : plan.at("retained"))
    Check(item.at("reason") == old_reason,
          "a new reason changed the automatic cleanup plan id");
  const auto described = lifecycle.Describe(test.run, plan);
  std::set<std::string> reasons;
  for (const auto &item : described.at("retained")) {
    Check(item.at("reason") != old_reason, "the response kept a vague reason");
    reasons.insert(item.at("reason").get<std::string>());
  }
  Check(reasons.size() == 3, "different causes had the same reason");
  (void)lifecycle.Retention(test.run);
  Check(lifecycle.Preview(test.run, test.admin.id, "").at("id") ==
                plan.at("id") &&
            *test.store.LoadControllerSetting(
                "training.storage.plan." + plan.at("id").get<std::string>()) ==
                saved,
        "an exact reason changed the saved plan");

  // A failed, open run shows why its completed work stays.
  test.run["control"] = "running";
  test.run["graph"]["edges"] = Json::array(
      {{{"source", "train"}, {"target", "next"}, {"targetHandle", "model"}}});
  test.run["stages"].push_back({{"key", "next"},
                                {"manual_status", "failed"},
                                {"job_ids", Json::array()}});
  test.SaveRun();
  bool found = false;
  for (const auto &item : lifecycle.Retention(test.run))
    if (item.at("job_id") == "done")
      found = item.at("reason").get<std::string>().find("not closed") !=
              std::string::npos;
  Check(found, "a failed open run hid why its completed work stays");
}

void HttpApprovalNeedsSignedInPerson() {
  Fixture test;
  test.AddManual();
  const auto choice = test.FinishInspection("manual", Fixture::Inventory());
  for (const auto *action : {"inspect", "release"}) {
    auto request = test.Request("POST", action, Fixture::Approval(choice));
    request.mcp_identity = McpRequestIdentity{test.admin.id, "key", false};
    Check(test.Send(request).status_code == 403,
          std::string("an MCP key could use ") + action);
    request.mcp_identity.reset();
    request.headers.erase("cookie");
    Check(test.Send(request).status_code == 401,
          std::string("a request without sign-in could use ") + action);
  }
  const auto retention = test.Send(test.Request("GET", "retention"));
  Check(retention.status_code == 200 &&
            retention.body.find("approval_required") != std::string::npos,
        "the retention response did not show the operator choice");
  const auto status = test.Send(test.Request("GET", "status"));
  Check(status.status_code == 200 &&
            Json::parse(status.body).at("stuck_releases").is_array(),
        "the node response did not include stuck releases");
  auto incomplete = Fixture::Approval(choice);
  incomplete.erase("accept_file_removal");
  Check(test.Send(test.Request("POST", "release", incomplete)).status_code ==
                422 &&
            test.Releases().empty(),
        "an incomplete HTTP approval started a release");
  Check(test.Send(test.Request("POST", "release", Fixture::Approval(choice)))
                .status_code == 202,
        "a signed-in person could not approve the exact release");
}
} // namespace

int training_operator_release_tests() {
  AutomaticCleanupKeepsOperatorWork();
  AutomaticCleanupDoesNotRetryRecordedRelease();
  OnlyExplicitConnectionFailuresRetry();
  ManualStopNeedsExactApproval();
  ManualStopNeedsVerifiedResults();
  NotStartedNeedsWorkerProof();
  ExactReasonsDoNotChangeSavedPlans();
  HttpApprovalNeedsSignedInPerson();
  return 0;
}
