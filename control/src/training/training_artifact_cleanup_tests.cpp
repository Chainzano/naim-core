#include "naim/api/model/model_library_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/model/model_library_service.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthSupportService;
using naim::controller::ModelLibraryHttpService;
using naim::controller::ModelLibraryHttpSupport;
using naim::controller::ModelLibraryService;
using naim::controller::ModelLibrarySupport;

int training_artifact_cleanup_tests() {
  using namespace naim::controller;
  using Json = nlohmann::json;
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("naim-cleanup-controller-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(directory);
  struct Scope {
    std::filesystem::path directory;
    ~Scope() { std::filesystem::remove_all(directory); }
  } scope{directory};
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  const auto owner =
      store.CreateBootstrapAdmin("cleanup-owner");
  auto check = [](bool ok, const char *message) {
    if (!ok)
      throw std::runtime_error(message);
  };
  auto reject = [&](auto function, const char *message) {
    bool refused = false;
    try {
      function();
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused, message);
  };
  McpKeys keys(path);
  const Json policy{{"name", "Cleanup test"},
                    {"model", "Fixture"},
                    {"permissions",
                     {{"training", {{"read", true}, {"manage", true}}},
                      {"models", {{"read", true}, {"manage", true}}}}},
                    {"model_delete", "training"}};
  const auto first = keys.Issue(owner.id, policy).at("key");
  const auto second = keys.Issue(owner.id, policy).at("key");
  const std::string key = first.at("id"), other = second.at("id");
  naim::RegisteredHostRecord host;
  host.node_name = "store01";
  host.registration_state = "registered";
  host.storage_role_enabled = true;
  host.capabilities_json =
      R"({"storage_root":"/storage","runtime_capabilities":{"training_artifact_cleanup":1}})";
  store.UpsertRegisteredHost(host);
  TrainingArtifactCleanup cleanup(store);
  sqlite3 *raw = nullptr;
  if (sqlite3_open(path.c_str(), &raw) != SQLITE_OK)
    throw std::runtime_error("Fixture open failed");
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
  const std::string winner(64, 'a'), loser(64, 'b'), base(64, 'c'),
      checkpoint(64, 'd');
  auto add = [&](const std::string &sha, const std::string &kind,
                 Json dependencies) {
    Json metadata{{"artifact_contract_version", 2},
                  {"sha256", sha},
                  {"kind", kind},
                  {"format", "fixture"},
                  {"dependencies", dependencies},
                  {"size_bytes", 32},
                  {"file_count", 1}};
    naim::SqliteStatement version(
        raw, "INSERT INTO training_artifact_versions VALUES(?1,?2,?3,1)");
    version.BindText(1, sha);
    version.BindText(2, kind);
    version.BindText(3, metadata.dump());
    version.StepDone();
    Json location{
        {"node_name", "store01"},
        {"path", "/storage/training/artifacts/v2/" + sha + "/payload"},
        {"manifest_path",
         "/storage/training/artifacts/manifests/" + sha + ".json"},
        {"manifest_sha256", sha},
        {"storage_publication", {{"node_name", "store01"}}}};
    naim::SqliteStatement replica(raw, "INSERT INTO training_artifact_replicas "
                                       "VALUES(?1,?2,'store01',?3,1,'ready')");
    replica.BindText(1, sha);
    replica.BindText(2, sha);
    replica.BindText(3, location.dump());
    replica.StepDone();
  };
  auto dependency = [&](const std::string &sha, const std::string &kind) {
    return Json::array({{{"key", "base"},
                         {"sha256", sha},
                         {"kind", kind},
                         {"format", "fixture"}}});
  };
  add(base, "model", Json::array());
  add(checkpoint, "checkpoint", dependency(base, "model"));
  add(winner, "model", dependency(checkpoint, "checkpoint"));
  add(loser, "model", dependency(base, "model"));
  naim::ModelTrainingJobRecord job;
  job.id = "cleanup-job";
  job.status = "completed";
  job.runner_profile = "naim-executor";
  job.training_config_json = R"({"gpu_ids":[0]})";
  store.UpsertModelTrainingJob(job);
  for (const auto &sha : {winner, loser, base, checkpoint}) {
    naim::SqliteStatement producer(
        raw, "INSERT INTO training_artifact_outputs VALUES(?1,?2)");
    producer.BindText(1, job.id);
    producer.BindText(2, sha);
    producer.StepDone();
  }
  Json run{
      {"id", "cleanup-run"},
      {"mcp_key_id", key},
      {"operator", {{"user_id", owner.id}}},
      {"graph",
       {{"nodes", Json::array({{{"id", "save"}, {"type", "save_model"}}})}}},
      {"stages",
       Json::array(
           {{{"key", "train"}, {"job_ids", Json::array({job.id})}},
            {{"key", "save"},
             {"job_ids", Json::array()},
             {"result",
              {{"sha256", winner}, {"library_run_id", "cleanup-run"}}}}})}};
  auto failed = job;
  failed.id = "failed-without-publication";
  failed.status = "failed";
  store.UpsertModelTrainingJob(failed);
  run["stages"].push_back(
      {{"key", "failed-train"}, {"job_ids", Json::array({failed.id})}});
  auto registered_failed = failed;
  registered_failed.id = "failed-with-registered-checkpoint";
  store.UpsertModelTrainingJob(registered_failed);
  {
    naim::SqliteStatement producer(
        raw, "INSERT INTO training_artifact_outputs VALUES(?1,?2)");
    producer.BindText(1, registered_failed.id);
    producer.BindText(2, checkpoint);
    producer.StepDone();
  }
  run["stages"].push_back({{"key", "recovered-train"},
                           {"job_ids", Json::array({registered_failed.id})}});
  store.UpsertModelTrainingRun({"cleanup-run", run.dump()});
  reject([&] { cleanup.Plan(run, "", owner.id, key, true, "", winner); },
         "training-only deletion unpinned a saved model");
  auto general_policy = policy;
  general_policy["model_delete"] = "all";
  const auto general = keys.Issue(owner.id, general_policy).at("key");
  const auto purge =
      cleanup.Plan(run, "", owner.id, general.at("id"), true, "", winner)
          .at("plan");
  check(purge.at("targets").size() == 1 &&
            purge.at("targets")[0].at("sha256") == winner,
        "general deletion did not select only its explicit saved model");
  auto plan = cleanup.Plan(run, winner, owner.id, key).at("plan");
  check(plan.at("targets").size() == 1 &&
            plan.at("targets")[0].at("sha256") == loser,
        "cleanup did not preserve winner and dependencies");
  check(std::count_if(plan.at("retained_attempts").begin(),
                      plan.at("retained_attempts").end(),
                      [&](const Json &entry) {
                        return entry.value("job_id", std::string{}) ==
                                   failed.id &&
                               entry.value("reason_code", std::string{}) ==
                                   "unverified_attempt";
                      }) == 1,
        "failed work without checked publication was not retained");
  check(std::none_of(plan.at("retained_attempts").begin(),
                     plan.at("retained_attempts").end(),
                     [&](const Json &entry) {
                       return entry.value("job_id", std::string{}) ==
                              registered_failed.id;
                     }),
        "registered failed-attempt output was ignored");
  const auto pin = cleanup.Plan(run, base, owner.id, key).at("plan");
  check(pin.at("targets").size() == 1,
        "a different keep value unpinned the recorded winner");
  reject([&] { cleanup.Plan(run, winner, owner.id, other); },
         "another key cleaned this run");
  reject(
      [&] { cleanup.ReadOwned(plan.at("id"), "cleanup-run", owner.id, other); },
      "plan identity crossed keys");
  // A long local history must not disable checked cleanup or hide a late pin.
  const Json large_history = {
      {"id", "large-history"},
      {"measurements", Json(std::vector<int>(1000001, 0))},
      {"late_reference", loser}};
  store.UpsertModelTrainingRun({"large-history", large_history.dump()});
  const auto protected_plan =
      cleanup.Plan(run, winner, owner.id, key).at("plan");
  check(protected_plan.at("targets").empty(),
        "large history lost its final protected model reference");
  store.UpsertModelTrainingRun({"large-history", R"({"id":"large-history"})"});
  Json shared{{"id", "consumer"}, {"input", loser}};
  store.UpsertModelTrainingRun({"consumer", shared.dump()});
  reject([&] { cleanup.Enqueue(plan.at("id"), owner.id, key); },
         "stale preview ignored a new consumer");
  shared.erase("input");
  store.UpsertModelTrainingRun({"consumer", shared.dump()});
  auto queued = cleanup.Enqueue(plan.at("id"), owner.id, key);
  check(queued.at("state") == "queued", "cleanup was not queued");
  reject([&] { TrainingArtifacts(store).Resolve(loser, "store01", false); },
         "retired artifact remained usable");
  check(TrainingArtifacts(store)
                .Resolve(winner, "store01", false)
                .at("sha256") == winner,
        "retirement blocked winner dependencies");
  const auto work = store.LoadHostAssignments(
      "store01", std::nullopt,
      "training-cleanup:" + plan.at("id").get<std::string>());
  check(work.size() == 1, "cleanup duplicated the node assignment");
  auto disabled = keys.Update(
      key, {{"revision", first.at("revision")}, {"enabled", false}});
  cleanup.ReconcileKeyAccess();
  check(cleanup.Inspect(plan.at("id")).at("state") == "stopped",
        "stop was reported as failure");
  reject([&] { cleanup.Enqueue(plan.at("id"), owner.id, key); },
         "disabled key resumed cleanup");
  keys.Update(key, {{"revision", disabled.at("revision")}, {"enabled", true}});
  cleanup.Enqueue(plan.at("id"), owner.id, key);
  const auto payload = Json::parse(work[0].desired_state_json).at("plan");
  Json receipt{
      {"cleanup_id", payload.at("cleanup_id")},
      {"cleanup_key", payload.at("cleanup_key")},
      {"complete", true},
      {"targets",
       Json::array({{{"sha256", loser},
                     {"manifest_sha256", loser},
                     {"root_relative_path", "training/artifacts/v2/" + loser},
                     {"logical_bytes", 32},
                     {"state", "released"}}})}};
  store.UpdateHostAssignmentStatus(work[0].id,
                                   naim::HostAssignmentStatus::Claimed);
  store.UpdateHostAssignmentProgress(
      work[0].id, Json{{"artifact_cleanup", receipt}}.dump());
  store.UpdateHostAssignmentStatus(work[0].id,
                                   naim::HostAssignmentStatus::Applied);
  check(cleanup.Inspect(plan.at("id")).at("complete"),
        "checked receipt did not finish cleanup");
  check(cleanup.Inspect(plan.at("id")).at("retained_attempts") ==
            plan.at("retained_attempts"),
        "cleanup result lost the retained failed-attempt report");
  // Completed status is a read: another connection can retain a write lease.
  naim::sqlite_store_support::Exec(raw, "BEGIN IMMEDIATE");
  try {
    check(cleanup.ReadOwned(plan.at("id"), "cleanup-run", owner.id, key)
              .at("complete"),
          "completed receipt could not be read during another write lease");
    naim::sqlite_store_support::Exec(raw, "COMMIT");
  } catch (...) {
    sqlite3_exec(raw, "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
  // The route gives the state of a deletion only to its owner.
  const ControllerRequestSupport request_support;
  const ModelLibraryService library{ModelLibrarySupport(request_support), {}, {}};
  const ModelLibraryHttpService models{ModelLibraryHttpSupport(library)};
  const auto status = [&](const std::string &session, const std::string &plan_id) {
    HttpRequest request;
    request.method = "POST";
    request.path = "/api/v1/model-library/deletion-status";
    request.headers = {{"x-naim-session-token", session}};
    request.body = Json{{"plan_id", plan_id}, {"run_id", "cleanup-run"}}.dump();
    const auto response = models.HandleRequest(path, RoutedRequest(request));
    return response ? *response : HttpResponse{0, "", "", {}};
  };
  store.CreateRegistrationInvite(owner.id, "invite-stranger", "2099-01-01 00:00:00");
  const auto stranger = store.CreateInvitedUser("invite-stranger", "stranger");
  AuthSupportService auth;
  const auto own = auth.CreateControllerSession(store, owner.id, "web");
  const auto foreign = auth.CreateControllerSession(store, stranger.id, "web");
  const auto answer = status(own, plan.at("id"));
  check(answer.status_code == 200 && Json::parse(answer.body).at("complete"),
        "the owner must read the state of its deletion");
  const auto unknown = status(own, "no-plan");
  check(unknown.status_code == 404, "an unknown plan must give 404");
  for (const auto &session : {foreign, std::string{}}) {
    const auto refused = status(session, plan.at("id"));
    check(refused.status_code == 404 && refused.body == unknown.body,
          "another caller must get the answer of an unknown plan");
  }
  const auto versions = TrainingArtifacts(store).List();
  const auto deleted =
      std::find_if(versions.begin(), versions.end(),
                   [&](const Json &v) { return v.at("sha256") == loser; });
  check(deleted != versions.end() && deleted->at("lifecycle") == "deleted" &&
            !deleted->at("available").get<bool>(),
        "deleted version still advertised availability");
  return 0;
}
