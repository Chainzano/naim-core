#include "training_route_test_client.h"

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_model_acceptance.h"
#include "naim/control/training/training_model_report.h"
#include "naim/control/training/training_recovery.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_workflow_catalog.h"
#include "naim/control/training/training_workflow_templates.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sqlite3.h>
#include <stdexcept>

using naim::HttpRequest;

using nlohmann::json;
namespace {
void Check(bool value, const std::string &message) {
  if (!value)
    throw std::runtime_error(message);
}
void RegisterObservedHost(naim::ControllerStore &store, naim::RegisteredHostRecord host) {
  store.UpsertControllerSetting("training.storage.policy." + host.node_name,
                                R"({"reserve_gib":0,"reserve_percent":0})");
  if (host.last_heartbeat_at.empty())
    host.last_heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertRegisteredHost(host);
  const auto capabilities = json::parse(host.capabilities_json);
  const auto root = capabilities.value("storage_root", std::string{});
  if (root.empty())
    return;
  naim::HostObservation observation;
  observation.node_name = host.node_name;
  observation.disk_telemetry_json = json{{"items", json::array({{
      {"disk_name", "storage-root"}, {"mount_point", root},
      {"free_bytes", 1024ULL * 1024 * 1024 * 1024}}})}}.dump();
  store.UpsertHostObservation(observation);
}
HttpRequest Request(const std::string &method, const std::string &path,
                    const json &body = json::object()) {
  HttpRequest r;
  r.method = method;
  r.path = "/api/v1/training/" + path;
  r.body = body.dump();
  return r;
}
void CheckOptionalRecoveryModelPort() {
  json inputs = json::array(
      {{{"key", "model"}, {"type", "model"}},
       {{"key", "vocabulary_model"}, {"type", "model"}, {"required", false}}});
  json config = {
      {"executor_operation", "train"},
      {"executor_manifest",
       {{"operations", json::array({{{"id", "train"}, {"inputs", inputs}}})}}}};
  const json artifact = {{"kind", "model"}, {"artifact_contract_version", 2}};
  Check(naim::controller::TrainingRecoveryPort(config, artifact,
                                               "weights_only") == "model",
        "an optional vocabulary model hid the required recovery model input");
  config["executor_manifest"]["operations"][0]["inputs"][1]["required"] = true;
  bool refused = false;
  try {
    (void)naim::controller::TrainingRecoveryPort(config, artifact,
                                                 "weights_only");
  } catch (const std::invalid_argument &) {
    refused = true;
  }
  Check(refused, "ambiguous required recovery model inputs were accepted");
  config["executor_manifest"]["operations"][0]["inputs"] =
      json::array({{{"key", "model"}, {"type", "model"}, {"required", false}}});
  Check(naim::controller::TrainingRecoveryPort(config, artifact,
                                               "weights_only") == "model",
        "the only optional model input could not receive saved weights");
}
void CheckPartialDraftUpdates(const std::filesystem::path &root) {
  const auto directory = root / "partial-draft";
  std::filesystem::create_directories(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto call = [&](const HttpRequest &request) {
    const auto response =
        client.Send(path, directory.string(), request);
    Check(response.has_value(), "partial draft request was not routed");
    return *response;
  };
  const json original = {
      {"output_name", "Two GPU readers"},
      {"storage_node", "store01"},
      {"gpu_budget_hours", 24},
      {"operator_username", "operator"},
      {"experiment_budget_id", "shared-budget"},
      {"graph", {{"nodes", json::array()}, {"edges", json::array()}}}};
  const auto created = call(Request("POST", "drafts", original));
  Check(created.status_code == 201, "partial update draft was not created");
  const auto first = json::parse(created.body).at("draft");
  const auto route = "drafts/" + first.at("id").get<std::string>();
  auto graph = original.at("graph");
  graph["nodes"].push_back({{"id", "reader"},
                            {"type", "train"},
                            {"settings", {{"gpu_ids", json::array({"3"})}}}});
  const json patch = {{"revision", first.at("revision")}, {"graph", graph}};
  const auto changed = call(Request("PATCH", route, patch));
  Check(changed.status_code == 200, "partial graph update failed");
  const auto next = json::parse(changed.body).at("draft");
  for (const auto &[key, value] : original.items())
    Check(next.at(key) == (key == "graph" ? graph : value),
          "partial graph update changed omitted field " + key);
  Check(call(Request("PATCH", route, patch)).status_code == 409,
        "a stale partial update overwrote the newer graph");
  const auto renamed = call(Request(
      "PATCH", route,
      {{"revision", next.at("revision")}, {"output_name", "Renamed readers"}}));
  Check(renamed.status_code == 200, "partial name update failed");
  const auto named = json::parse(renamed.body).at("draft");
  Check(named.at("output_name") == "Renamed readers" &&
            named.at("graph") == graph && named.at("gpu_budget_hours") == 24 &&
            named.at("storage_node") == "store01" &&
            named.at("experiment_budget_id") == "shared-budget" &&
            named.at("operator_username") == "operator",
        "partial name update lost graph, ownership or budget settings");
  const auto cleared = call(Request("PATCH", route,
                                    {{"revision", named.at("revision")},
                                     {"gpu_budget_hours", 0},
                                     {"storage_node", ""}}));
  Check(cleared.status_code == 200,
        "explicit empty draft settings were refused");
  const auto final = json::parse(cleared.body).at("draft");
  Check(final.at("gpu_budget_hours") == 0 && final.at("storage_node") == "" &&
            final.at("output_name") == "Renamed readers" &&
            final.at("graph") == graph,
        "explicit empty settings did not replace their previous values");
}
void CheckMeasuredProgress(const std::filesystem::path &root) {
  const auto directory = root / "measured-progress";
  std::filesystem::create_directories(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  naim::ModelTrainingJobRecord job;
  job.id = "running-check";
  job.status = job.phase = "running";
  job.node_name = "compute";
  job.output_root = directory.string();
  job.progress_store_path = (directory / "progress.sqlite").string();
  store.UpsertModelTrainingJob(job);
  const json run = {{"id", "progress-run"}, {"control", "running"},
      {"budget", {{"limit_hours", 24}}},
      {"graph", {{"nodes", json::array({{{"id", "check"}, {"type", "evaluate"}}})},
                 {"edges", json::array()}}},
      {"stages", json::array({{{"key", "check"}, {"label", "Complete check"},
          {"manual", true}, {"manual_status", "pending"},
          {"job_ids", json::array({job.id})}}})}};
  store.UpsertModelTrainingRun({"progress-run", run.dump()});
  const auto now = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  naim::controller::TrainingProgressStore progress(job.progress_store_path);
  progress.Open();
  progress.Append("metric", {{"rows_done", 1}, {"ts", now - 60}});
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto observed = [&] {
    service.PumpWorkflows(path, directory.string());
    return json::parse(store.LoadModelTrainingRun("progress-run")->payload_json)
        .at("stages")[0].at("work_progress");
  };
  Check(observed().at("ts") == now - 60, "measured check progress was not saved");
  progress.Append("event", {{"phase", "executor-running"}, {"ts", now}});
  progress.Append("metric", {{"rows_done", 1}, {"ts", now},
      {"elapsed_seconds", 60}, {"gpu_budget_used_hours", .1}, {"source_offset", 100}});
  Check(observed().at("ts") == now - 60,
        "heartbeats and accounting updates hid missing work progress");
  progress.Append("metric", {{"rows_done", 2}, {"ts", now}});
  Check(observed().at("ts") == now,
        "a completed recording did not advance measured work progress");
}
void CheckExecutorWriteEstimates(const json &executor) {
  constexpr std::uint64_t gib = 1024ULL * 1024 * 1024;
  const json disk = {{"temporary_bytes", gib}, {"input_multiplier", 0},
                     {"model_multiplier", 2},  {"checkpoint_multiplier", 2},
                     {"checkpoint_copies", 0}, {"complete", false}};
  using naim::controller::TrainingExecutorWriteEstimate;
  Check(TrainingExecutorWriteEstimate(disk, 1000 * gib, 4 * gib, 40 * gib) ==
            89 * gib,
        "checkpoint workspace did not use the connected checkpoint bytes");
  Check(TrainingExecutorWriteEstimate(disk, 10000 * gib, 4 * gib, 0) == 9 * gib,
        "read-only dataset size changed model calibration writes");
  auto legacy = disk;
  legacy.erase("checkpoint_multiplier");
  legacy["checkpoint_copies"] = 2;
  Check(TrainingExecutorWriteEstimate(legacy, 1000 * gib, 4 * gib, 40 * gib) ==
            41 * gib,
        "native optimizer checkpoint reservation changed");
  auto manifest = executor;
  manifest["operations"][0]["resources"]["disk_usage"] = disk;
  Check(naim::controller::ValidateTrainingExecutor(manifest) == manifest,
        "typed checkpoint workspace profile was refused");
  manifest["operations"][0]["resources"]["disk_usage"]
          ["checkpoint_multiplier"] = -1;
  bool refused = false;
  try {
    naim::controller::ValidateTrainingExecutor(manifest);
  } catch (const std::exception &) {
    refused = true;
  }
  Check(refused, "negative checkpoint workspace multiplier was accepted");
}

void CheckSharedCompletionBudget(const std::filesystem::path &root, json executor) {
  const auto directory = root / "shared-completion-budget";
  std::filesystem::create_directory(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  store.CreateBootstrapAdmin("operator");
  naim::RegisteredHostRecord host;
  host.node_name = "compute";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.storage_role_enabled = true;
  host.capabilities_json = R"({"storage_root":"/storage","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
  RegisterObservedHost(store, host);
  executor["operations"][0]["resources"]["gpu"] = true;
  store.UpsertControllerSetting("training.executors.v1", json::array({executor}).dump());
  naim::controller::TrainingBudgetLedger ledger(path);
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto call = [&](const HttpRequest &request) {
    return *client.Send(path, directory.string(), request);
  };
  const json graph = {{"nodes", json::array({{{"id", "check"},
      {"type", "runtime.files.prepare"}, {"settings", {{"node_name", "compute"},
      {"gpu_ids", json::array({"0"})}, {"parameters", json::object()}}}}})},
      {"edges", json::array()}};
  const auto created = call(Request("POST", "drafts", {{"output_name", "Shared completion"},
      {"storage_node", "compute"}, {"gpu_budget_hours", 24},
      {"graph", graph}}));
  Check(created.status_code == 201, "shared completion draft was refused");
  const auto draft = json::parse(created.body).at("draft");
  const auto started = call(Request("POST", "drafts/" + draft.at("id").get<std::string>() + "/start",
                                  {{"revision", draft.at("revision")}}));
  Check(started.status_code == 202, "shared completion run was refused: " + started.body);
  const auto run_id = json::parse(started.body).at("run").at("id").get<std::string>();
  const auto budget_id = json::parse(started.body).at("run").at("experiment_budget_id");
  const auto earlier = ledger.Reserve(budget_id, "earlier-run/check", "earlier-run",
                                       "earlier-check", "compute", 1, 12345678);
  ledger.Activate(earlier.at("id"), 800, "compute");
  ledger.Settle(earlier.at("id"), 800, 10593067, "earlier-final");
  service.PumpWorkflows(path, directory.string());
  const auto run = json::parse(store.LoadModelTrainingRun(run_id)->payload_json);
  Check(!run.at("stages")[0].at("job_ids").empty(),
        "a completion action waited despite a usable shared balance");
  const auto job_id = run.at("stages")[0].at("job_ids").back().get<std::string>();
  const auto lease = ledger.FindReservation(run_id + "/" + job_id);
  Check(lease && lease->at("maximum_gpu_ms") == 75806933,
        "completion dispatch ignored other runs or rounded above the shared balance");
  service.PumpWorkflows(path, directory.string());
  Check(ledger.Leases(budget_id).size() == 2,
        "repeated completion dispatch created another reservation");
}

void CheckStorageCapacityAdmission(const std::filesystem::path &root,
                                   json executor) {
  const auto directory = root / "storage-admission";
  std::filesystem::create_directory(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  store.CreateBootstrapAdmin("operator");
  store.UpsertControllerSetting("training.storage.policy.compute",
                                R"({"reserve_gib":0,"reserve_percent":0})");
  naim::RegisteredHostRecord host;
  host.node_name = "compute";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.capabilities_json =
      R"({"storage_root":"/storage","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
  host.storage_role_enabled = true;
  RegisterObservedHost(store, host);
  executor["operations"][0]["resources"]["gpu"] = true;
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({executor}).dump());
  naim::HostObservation observation;
  observation.node_name = host.node_name;
  observation.disk_telemetry_json =
      json{{"items", json::array({{{"disk_name", "storage-root"},
                                   {"mount_point", "/storage"},
                                   {"free_bytes", std::uint64_t{0}}}})}}
          .dump();
  store.UpsertHostObservation(observation);
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto call = [&](const HttpRequest &request) {
    const auto response =
        client.Send(path, directory.string(), request);
    Check(response.has_value(), "storage admission request was not routed");
    return *response;
  };
  const json graph = {
      {"nodes", json::array({{{"id", "work"},
                              {"type", "runtime.files.prepare"},
                              {"settings",
                               {{"node_name", "compute"}, {"max_minutes", 1},
                                {"workspace_disk_gib", 2.0 / 1024},
                                {"gpu_ids", json::array({"0"})},
                                {"parameters", json::object()}}}}})},
      {"edges", json::array()}};
  const auto draft_response =
      call(Request("POST", "drafts",
                   {{"output_name", "Storage admission"},
                    {"storage_node", "compute"},
                    {"gpu_budget_hours", 1},
                    {"graph", graph}}));
  Check(draft_response.status_code == 201,
        "storage admission draft was refused");
  const auto id =
      json::parse(draft_response.body).at("draft").at("id").get<std::string>();
  const auto started = call(
      Request("POST", "drafts/" + id + "/start",
              {{"revision",
                json::parse(draft_response.body).at("draft").at("revision")}}));
  Check(started.status_code == 202,
        "storage admission run was refused: " + started.body);
  const auto run_id =
      json::parse(started.body).at("run").at("id").get<std::string>();
  for (int pass = 0; pass < 3; ++pass)
    service.PumpWorkflows(path, directory.string());
  const auto waiting =
      json::parse(call(Request("GET", "runs/" + run_id)).body).at("run");
  Check(waiting.at("stages")[0].at("status") == "queued" &&
            waiting.at("stages")[0].at("resource_wait").at("required_bytes") ==
                2097152 &&
            waiting.at("phase").get<std::string>().starts_with(
                "Waiting for storage") &&
            store.LoadModelTrainingJobs().empty() &&
            store.LoadHostAssignments().empty(),
        "storage pressure created compute work or exhausted an attempt");
  naim::controller::TrainingBudgetLedger ledger(path);
  Check(
      ledger.Read(waiting.at("experiment_budget_id")).at("reserved_gpu_ms") ==
          0,
      "storage admission reserved GPU allowance before capacity was available");
  // A storage wait has no worker job yet. It must still be possible to select
  // a compatible corrected estimate without fabricating a worker attempt.
  auto corrected_executor = executor;
  corrected_executor["version"] = "2";
  corrected_executor["image"] =
      "example.invalid/files@sha256:" + std::string(64, '2');
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({corrected_executor}).dump());
  const auto pending_snapshot =
      json::parse(call(Request("GET", "runs/" + run_id + "/snapshot")).body)
          .at("run");
  Check(pending_snapshot.at("stages")[0].at("executor_versions").size() == 2,
        "an undispatched action hid compatible executor versions");
  const auto before_update = store.LoadModelTrainingRun(run_id)->payload_json;
  const auto recovery_route = "runs/" + run_id + "/blocks/work/recover";
  Check(call(Request("POST", recovery_route,
                     {{"action", "new_attempt"},
                      {"executor_update", std::string(64, '0')}}))
                .status_code == 422 &&
            store.LoadModelTrainingRun(run_id)->payload_json == before_update,
        "an undispatched action accepted an unregistered executor");
  auto incompatible = corrected_executor;
  incompatible["operations"][0]["resources"]["gpu"] = false;
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({incompatible}).dump());
  Check(call(Request("POST", recovery_route,
                     {{"action", "new_attempt"},
                      {"executor_update",
                       naim::ComputeSha256Hex(incompatible.dump())}}))
                .status_code == 422 &&
            store.LoadModelTrainingRun(run_id)->payload_json == before_update,
        "an undispatched action changed its CUDA contract");
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({corrected_executor}).dump());
  const json update = {
      {"action", "new_attempt"},
      {"executor_update", naim::ComputeSha256Hex(corrected_executor.dump())}};
  const auto first_update = call(Request("POST", recovery_route, update));
  Check(first_update.status_code == 200,
        "a queued storage action could not select its corrected executor: " +
            first_update.body);
  Check(call(Request("POST", recovery_route, update)).status_code == 200,
        "a repeated pending executor update was refused");
  const auto updated =
      json::parse(store.LoadModelTrainingRun(run_id)->payload_json);
  Check(updated.at("stages")[0].at("executor_manifest") ==
                corrected_executor &&
            updated.at("stages")[0].at("attempt") == 1 &&
            updated.at("stages")[0].at("job_ids").empty() &&
            updated.at("executor_revisions").size() == 1 &&
            store.LoadModelTrainingJobs().empty() &&
            store.LoadHostAssignments().empty() &&
            ledger.Read(waiting.at("experiment_budget_id"))
                    .at("reserved_gpu_ms") == 0,
        "a pending executor update created work, cost or duplicate history");
  auto disks = json::parse(observation.disk_telemetry_json);
  disks["items"][0]["free_bytes"] = 4ULL * 1024 * 1024;
  observation.disk_telemetry_json = "{}";
  store.UpsertHostObservation(observation);
  service.PumpWorkflows(path, directory.string());
  const auto unknown = json::parse(call(Request("GET", "runs/" + run_id)).body).at("run");
  Check(unknown.at("stages")[0].at("resource_wait").at("type") == "storage_telemetry" &&
            store.LoadModelTrainingJobs().empty(),
        "missing disk telemetry admitted compute work");
  naim::ModelTrainingJobRecord other;
  other.id = "other-workspace";
  other.node_name = "compute";
  other.status = "running";
  other.training_config_json = json{{"min_free_disk_bytes", 3ULL * 1024 * 1024}}.dump();
  store.UpsertModelTrainingJob(other);
  observation.disk_telemetry_json = disks.dump();
  store.UpsertHostObservation(observation);
  service.PumpWorkflows(path, directory.string());
  Check(store.LoadModelTrainingJobs().size() == 1 && store.LoadHostAssignments().empty(),
        "active workspace reservations were ignored");
  other.training_config_json =
      json{{"gpu_ids", json::array({"0"})}}.dump();
  store.UpsertModelTrainingJob(other);
  service.PumpWorkflows(path, directory.string());
  const auto gpu_wait =
      json::parse(call(Request("GET", "runs/" + run_id)).body).at("run");
  Check(gpu_wait.at("stages")[0].at("resource_wait").at("type") ==
                "gpu_busy" &&
            gpu_wait.at("phase").get<std::string>().starts_with(
                "Waiting for the requested GPUs") &&
            !gpu_wait.at("stages")[0].at("resource_wait").contains(
                "available_bytes") &&
            store.LoadModelTrainingJobs().size() == 1 &&
            store.LoadHostAssignments().empty() &&
            ledger.Read(waiting.at("experiment_budget_id"))
                    .at("reserved_gpu_ms") == 0,
        "GPU contention kept a stale storage wait or created compute work");
  other.status = "completed";
  store.UpsertModelTrainingJob(other);
  service.PumpWorkflows(path, directory.string());
  Check(store.LoadModelTrainingJobs().size() == 2 &&
            store.LoadHostAssignments().size() == 1,
        "a storage wait did not dispatch once capacity became available");
  const auto dispatched = store.LoadModelTrainingJobs();
  const auto current = std::find_if(dispatched.begin(), dispatched.end(),
      [&](const auto &job) { return job.id != other.id; });
  Check(current != dispatched.end() &&
            json::parse(current->training_config_json)
                    .at("executor_manifest") == corrected_executor,
        "the admitted job lost its selected pending executor");
  const auto ready =
      json::parse(call(Request("GET", "runs/" + run_id)).body).at("run");
  Check(!ready.at("stages")[0].contains("resource_wait"),
        "a dispatched action retained its resource wait");
  Check(call(Request("POST", recovery_route, update)).status_code == 409,
        "executor recovery bypassed an active worker job");
}
void CheckSkippedBranchInputs(const std::filesystem::path &root, json executor) {
  for (const bool allow_skipped : {false, true}) {
    const auto directory = root / (allow_skipped ? "join-skipped" : "propagate-skipped");
    std::filesystem::create_directory(directory);
    const auto path = (directory / "controller.sqlite").string();
    naim::ControllerStore store(path);
    store.Initialize();
    store.CreateBootstrapAdmin("operator");
    naim::RegisteredHostRecord host;
    host.node_name = "compute";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    host.capabilities_json = R"({"storage_root":"/storage","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
    RegisterObservedHost(store, host);
    naim::HostObservation observation;
    observation.node_name = "compute";
    observation.disk_telemetry_json = R"({"items":[{"disk_name":"storage-root","mount_point":"/storage","free_bytes":4294967296}]})";
    store.UpsertHostObservation(observation);
    auto join = executor.at("operations")[0];
    join["id"] = "join";
    join["inputs"] = json::array({{{"key", "reports"}, {"type", "report"},
        {"accepts", json::array({"model", "report"})}, {"multiple", true},
        {"allow_skipped", allow_skipped}, {"label", "Completed results"},
        {"description", "Wait for completed or explicitly skipped branches."}}});
    auto trial_executor = executor;
    trial_executor["operations"].push_back(join);
    store.UpsertControllerSetting("training.executors.v1", json::array({trial_executor}).dump());
    naim::controller::ControllerRequestSupport support;
    naim::controller::TrainingService service(support, {});
    const naim::controller::TrainingRouteTestClient client(service);
    const auto call = [&](const HttpRequest &request) {
      return *client.Send(path, directory.string(), request);
    };
    const json graph = {{"nodes", json::array({
        {{"id", "base"}, {"type", "model"}, {"settings", {{"model_path", "/models/base"}}}},
        {{"id", "gate"}, {"type", "condition"}, {"settings", {{"operator", "is_true"}, {"metric", "eligible"}, {"purpose", "branch"}}}},
        {{"id", "branch"}, {"type", "runtime.files.prepare"}, {"settings", {{"node_name", "compute"}}}},
        {{"id", "join"}, {"type", "runtime.files.join"}, {"settings", {{"node_name", "compute"}}}}
    })}, {"edges", json::array({
        {{"source", "base"}, {"target", "gate"}, {"targetHandle", "report"}},
        {{"source", "gate"}, {"target", "branch"}, {"targetHandle", "after"}},
        {{"source", "base"}, {"target", "join"}, {"targetHandle", "reports"}},
        {{"source", "branch"}, {"sourceHandle", "report"}, {"target", "join"}, {"targetHandle", "reports"}}
    })}};
    const auto created = call(Request("POST", "drafts", {{"output_name", "Conditional join"},
        {"storage_node", "compute"}, {"gpu_budget_hours", 1}, {"graph", graph}}));
    Check(created.status_code == 201, "conditional join draft failed: " + created.body);
    const auto draft = json::parse(created.body).at("draft");
    const auto started = call(Request("POST", "drafts/" + draft.at("id").get<std::string>() + "/start", {{"revision", draft.at("revision")}}));
    Check(started.status_code == 202, "conditional join start failed: " + started.body);
    const auto id = json::parse(started.body).at("run").at("id").get<std::string>();
    auto record = *store.LoadModelTrainingRun(id);
    auto raw = json::parse(record.payload_json);
    for (auto &stage : raw["stages"]) {
      if (stage.at("key") == "base") {
        stage["manual_status"] = "completed";
        stage["result"] = {{"model_path", "/models/base"}, {"eligible", false}};
      }
    }
    record.payload_json = raw.dump();
    store.UpsertModelTrainingRun(record);
    service.PumpWorkflows(path, directory.string());
    const auto jobs = store.LoadModelTrainingJobs();
    if (allow_skipped) {
      Check(jobs.size() == 1, "join did not run after an explicitly skipped branch");
      const auto config = json::parse(jobs[0].training_config_json);
      const auto assignments = store.LoadHostAssignments(
          jobs[0].node_name, std::nullopt, "training:" + jobs[0].id);
      Check(assignments.size() == 1 &&
                json::parse(assignments[0].desired_state_json).value("controller_workflow_inputs", false),
            "workflow input authority missing");
      const auto& inputs = config.at("executor_inputs");
      Check(inputs.at("reports").size() == 1 && inputs.at("reports")[0].at("kind") == "model",
            "join received the skipped branch or lost its completed reference");
    } else {
      Check(jobs.empty(), "ordinary dependencies ignored a skipped branch");
    }
  }
}
void CheckSavedResultSelection(const std::filesystem::path &root,
                               const json &executor) {
  const auto directory = root / "selected-results";
  std::filesystem::create_directory(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  store.CreateBootstrapAdmin("operator");
  naim::RegisteredHostRecord host;
  host.node_name = "storage";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.storage_role_enabled = true;
  host.capabilities_json =
      R"({"storage_root":"/storage","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
  RegisterObservedHost(store, host);
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({executor}).dump());
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto call = [&](const HttpRequest &request) {
    const auto response =
        client.Send(path, directory.string(), request);
    Check(response.has_value(), "study result request was not routed");
    return *response;
  };
  // Study selection must resolve an existing immutable output without a fake
  // block.
  for (const bool registered : {false, true}) {
    for (const std::string failure : {"", "changed", "unfinished", "missing"}) {
      json candidate = {
          {"id", "candidate"},
          {"type", "model"},
          {"settings", {{"model_id", "base"}, {"model_path", "/models/base"}}}};
      if (registered)
        candidate = {
            {"id", "candidate"},
            {"type", "runtime.files.prepare"},
            {"settings",
             {{"node_name", "storage"}, {"parameters", {{"seed", 7}}}}}};
      const std::string handle = registered ? "report" : "output";
      const json selected_graph = {
          {"nodes", json::array({candidate,
                                 {{"id", "study"},
                                  {"type", "condition"},
                                  {"settings", json::object()}},
                                 {{"id", "winner"},
                                  {"type", "select_result"},
                                  {"settings", json::object()}}})},
          {"edges", json::array({{{"source", "candidate"},
                                  {"sourceHandle", handle},
                                  {"target", "study"},
                                  {"targetHandle", "report"}},
                                 {{"source", "study"},
                                  {"target", "winner"},
                                  {"targetHandle", "selection"}}})}};
      const auto created =
          call(Request("POST", "drafts",
                       {{"output_name", "Immutable study result"},
                        {"graph", selected_graph},
                        {"storage_node", "storage"},
                        {"gpu_budget_hours", 1}}));
      Check(created.status_code == 201,
            "study result draft failed: " + created.body);
      const auto draft = json::parse(created.body).at("draft");
      const auto started = call(Request(
          "POST", "drafts/" + draft.at("id").get<std::string>() + "/start",
          {{"revision", draft.at("revision")}}));
      Check(started.status_code == 202,
            "study result start failed: " + started.body);
      const auto id = json::parse(started.body).at("run").at("id");
      auto record = *store.LoadModelTrainingRun(id);
      auto raw = json::parse(record.payload_json);
      json output = {{"model_path", "/models/study-candidate"},
                     {"marker", "measured"}};
      if (registered)
        output["kind"] = "report";
      auto identity = output;
      identity.update({{"kind", registered ? "report" : "model"},
                       {"workflow_run_id", id},
                       {"workflow_stage_id", "candidate"},
                       {"workflow_output_key", handle}});
      const auto checksum = naim::ComputeSha256Hex(identity.dump());
      const json selection = {
          {"kind", "report"},
          {"complete", true},
          {"passed", true},
          {"source_stage_id", failure == "missing" ? "absent" : "candidate"},
          {"source_handle", handle},
          {"source_result_id",
           failure == "changed" ? "different-result" : checksum}};
      for (auto &stage : raw["stages"]) {
        if (stage.at("key") == "candidate") {
          stage["manual_status"] =
              failure == "unfinished" ? "failed" : "completed";
          stage["result"] =
              registered ? json{{"outputs", {{"report", output}}}} : output;
        } else if (stage.at("key") == "study") {
          stage["manual_status"] = "completed";
          stage["result"] = selection;
        }
      }
      record.payload_json = raw.dump();
      store.UpsertModelTrainingRun(record);
      service.PumpWorkflows(path, directory.string());
      const auto snapshot =
          json::parse(call(Request("GET", "runs/" + id.get<std::string>() +
                                              "/snapshot"))
                          .body)
              .at("run");
      const auto &winner = *std::find_if(
          snapshot.at("stages").begin(), snapshot.at("stages").end(),
          [](const json &stage) { return stage.at("key") == "winner"; });
      Check(winner.at("status") == (failure.empty() ? "completed" : "failed"),
            "study selection resolved the wrong state: " + winner.dump());
      if (failure.empty())
        Check(winner.at("result").at("workflow_result_id") == checksum &&
                  winner.at("result").at("marker") == "measured" &&
                  winner.at("result")
                          .at("trial_selection")
                          .at("source_result_id") == checksum,
              "study selection changed its measured output or identity");
      if (failure == "changed") {
        auto saved = *store.LoadModelTrainingRun(id);
        auto corrected = json::parse(saved.payload_json);
        for (auto &stage : corrected["stages"])
          if (stage.at("key") == "study")
            stage["result"]["source_result_id"] = checksum;
        saved.payload_json = corrected.dump();
        store.UpsertModelTrainingRun(saved);
        const auto recovered = call(Request(
            "POST", "runs/" + id.get<std::string>() + "/blocks/winner/recover",
            {{"action", "new_attempt"}}));
        Check(recovered.status_code == 200,
              "saved-result recovery failed: " + recovered.body);
        service.PumpWorkflows(path, directory.string());
        const auto final =
            json::parse(call(Request("GET", "runs/" + id.get<std::string>() +
                                                "/snapshot"))
                            .body)
                .at("run");
        const auto &selected = *std::find_if(
            final.at("stages").begin(), final.at("stages").end(),
            [](const json &stage) { return stage.at("key") == "winner"; });
        Check(final.at("status") == "completed" &&
                  selected.at("status") == "completed" &&
                  !selected.contains("recovery_pending") &&
                  selected.at("attempt") == 1 && selected.at("job_ids").empty(),
              "a recovered synchronous result remained queued or repeated "
              "compute");
        auto completed = *store.LoadModelTrainingRun(id);
        auto retained = json::parse(completed.payload_json);
        for (auto &stage : retained["stages"])
          if (stage.at("key") == "winner")
            stage["recovery_pending"] = true;
        completed.payload_json = retained.dump();
        store.UpsertModelTrainingRun(completed);
        Check(json::parse(call(Request("GET", "runs/" + id.get<std::string>() +
                                                  "/snapshot"))
                              .body)
                      .at("run")
                      .at("status") == "completed",
              "a retained recovery flag overrode a completed action");
      }
    }
  }
}
void CheckResourceSourceNames(const std::filesystem::path &root) {
  const auto directory = root / "resource-source-names";
  std::filesystem::create_directory(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  for (const std::string suffix : {"one", "two", "standalone"}) {
    naim::ModelTrainingJobRecord job;
    job.id = "reader-" + suffix;
    job.status = "completed";
    job.method = "ctc_head";
    job.node_name = "compute";
    job.base_model_path = "/models/encoder";
    job.output_root = "/compute/" + job.id;
    job.output_name = "Train reader";
    job.training_config_json = "{}";
    store.UpsertModelTrainingJob(job);
    naim::HostAssignment assignment;
    assignment.node_name = job.node_name;
    assignment.plane_name = "training:" + job.id;
    assignment.assignment_type = "model-training-run";
    assignment.desired_generation = 1;
    assignment.status = naim::HostAssignmentStatus::Applied;
    assignment.progress_json =
        json{{"report",
              {{"artifact_type", "asr"},
               {"artifact_path", job.output_root + "/asr"}}}}
            .dump();
    store.EnsureHostAssignment(assignment);
    if (suffix != "standalone") {
      const json run = {
          {"id", "run-" + suffix},
          {"output_name", "Experiment " + suffix},
          {"stages", json::array({{{"key", "train"}, {"job_ids", {job.id}}}})}};
      store.UpsertModelTrainingRun({"run-" + suffix, run.dump()});
    }
  }
  const json reused = {{"id", "reused-run"},
                       {"output_name", "Reuse work"},
                       {"stages", json::array({{{"key", "reuse"},
                                                {"job_ids", {"reader-one"}},
                                                {"reused", true}}})}};
  store.UpsertModelTrainingRun({"reused-run", reused.dump()});
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto response = client.Send(path, directory.string(),
                                              Request("GET", "resources"));
  Check(response && response->status_code == 200,
        "source resource request failed");
  const auto models = json::parse(response->body).at("models");
  for (const std::string suffix : {"one", "two", "standalone"}) {
    const auto found =
        std::find_if(models.begin(), models.end(), [&](const json &model) {
          return model.at("id") == "reader:reader-" + suffix;
        });
    Check(found != models.end(), "qualified reader is missing");
    if (suffix == "standalone") {
      Check(!found->contains("source_run_id") &&
                found->at("name") == "Train reader · selected reader",
            "a standalone model received a false source run");
    } else {
      Check(found->at("source_run_id") == "run-" + suffix &&
                found->at("source_run_name") == "Experiment " + suffix &&
                found->at("name") == "Experiment " + suffix +
                                         " · Train reader · selected reader",
            "reader choices lost their owning run or used a reuse run");
    }
  }
}
void CheckStoppedFileReconciliation(const std::filesystem::path &root,
                                    const json &executor) {
  for (const auto &[state, gpu] :
       std::vector<std::pair<std::string, bool>>{{"absent", false},
                                                 {"exited", false},
                                                 {"running", false},
                                                 {"absent", true},
                                                 {"exited", true}}) {
    const auto directory =
        root / ("stopped-file-" + state + (gpu ? "-gpu" : ""));
    std::filesystem::create_directories(directory);
    const auto path = (directory / "controller.sqlite").string();
    naim::ControllerStore store(path);
    store.Initialize();
    naim::RegisteredHostRecord host;
    host.node_name = "store01";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    host.capabilities_json =
        R"({"storage_root":"/storage","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
    RegisterObservedHost(store, host);
    auto selected_executor = executor;
    selected_executor["operations"][0]["resources"]["gpu"] = gpu;
    store.UpsertControllerSetting("training.executors.v1",
                                  json::array({selected_executor}).dump());
    naim::controller::ControllerRequestSupport support;
    naim::controller::TrainingService service(support, {});
    const naim::controller::TrainingRouteTestClient client(service);
    const auto call = [&](const HttpRequest &request) {
      const auto response =
          client.Send(path, directory.string(), request);
      Check(response.has_value(), "file stop request was not routed");
      return *response;
    };
    json graph = {
        {"nodes", json::array({{{"id", "work"},
                                {"type", "runtime.files.prepare"},
                                {"settings",
                                 {{"node_name", "store01"},
                                  {"parameters", json::object()}}}}})},
        {"edges", json::array()}};
    if (gpu)
      graph["nodes"][0]["settings"]["gpu_ids"] = json::array({"0"});
    const auto draft =
        json::parse(call(Request("POST", "drafts",
                                 {{"output_name", "Stopped file check"},
                                  {"storage_node", "store01"},
                                  {"gpu_budget_hours", gpu ? .1 : 0},
                                  {"graph", graph}}))
                        .body)
            .at("draft");
    const auto started = call(Request(
        "POST", "drafts/" + draft.at("id").get<std::string>() + "/start",
        {{"revision", draft.at("revision")}}));
    Check(started.status_code == 202, "file stop fixture did not start");
    const auto run_id =
        json::parse(started.body).at("run").at("id").get<std::string>();
    service.PumpWorkflows(path, directory.string());
    auto job = store.LoadModelTrainingJobs().front();
    const auto assignment =
        store
            .LoadHostAssignments("store01", std::nullopt, "training:" + job.id)
            .back();
    if (!gpu)
      store.UpdateHostAssignmentStatus(assignment.id,
                                       naim::HostAssignmentStatus::Claimed);
    job.status = gpu ? "queued" : "running";
    job.phase = gpu ? "queued" : "preparing-inputs";
    store.UpsertModelTrainingJob(job);
    Check(call(Request("POST", "runs/" + run_id + "/stop")).status_code == 200,
          "file stop fixture did not accept stop");
    Check(store.LoadModelTrainingJob(job.id)->status == "stopping",
          "file operation stopped without worker confirmation");
    if (gpu) {
      naim::controller::TrainingBudgetLedger expired(path, [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
                   .count() +
               600001;
      });
      expired.ExpireQueued();
    }
    const auto probe =
        call(Request("POST", "runs/" + run_id + "/blocks/work/recover",
                     {{"action", "reconcile"}}));
    Check(probe.status_code == 202,
          "stopped file operation could not reconcile");
    const int probe_id = json::parse(probe.body).at("probe_assignment_id");
    store.UpdateHostAssignmentStatus(probe_id,
                                     naim::HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(probe_id,
                                       json{{"probe",
                                             {{"job_id", job.id},
                                              {"assignment_id", assignment.id},
                                              {"running", state == "running"},
                                              {"state", state}}}}
                                           .dump());
    store.UpdateHostAssignmentStatus(probe_id,
                                     naim::HostAssignmentStatus::Applied);
    service.PumpWorkflows(path, directory.string());
    service.PumpWorkflows(path, directory.string());
    const auto run =
        json::parse(call(Request("GET", "runs/" + run_id + "/snapshot")).body)
            .at("run");
    Check(
        store.LoadModelTrainingJob(job.id)->status ==
            (state == "running" ? "running" : "stopped"),
        "worker file confirmation did not preserve its actual execution state");
    Check(run.at("has_active_stages") == (state == "running") &&
              run.at("budget").at("used_gpu_ms") == 0,
          "file stop confirmation changed GPU use or retained a stopped active "
          "stage");
    Check(store.LoadHostAssignments("store01", std::nullopt,
                                    "training:" + job.id)
                  .size() == 1,
          "file reconciliation dispatched another attempt");
    if (state != "running")
      Check(!store.RetryFailedHostAssignment(
                assignment.id, "retry confirmed stopped work"),
            "a confirmed stopped assignment could retry after reconciliation");
    Check(!run.at("can_continue").get<bool>() &&
              call(Request("POST", "runs/" + run_id + "/resume"))
                      .status_code == 409,
          "whole-workflow continuation bypassed interrupted action recovery");
    if (gpu) {
      Check(call(Request("POST", "runs/" + run_id + "/blocks/work/recover",
                         {{"action", "new_attempt"}}))
                    .status_code == 200,
            "a confirmed unclaimed GPU action could not recover");
      service.PumpWorkflows(path, directory.string());
      Check(store.LoadModelTrainingJob(run_id + "-work-1").has_value(),
            "unclaimed GPU recovery did not dispatch a fresh attempt");
    } else if (state == "exited") {
      // The worker has confirmed termination. Model a checked workspace
      // release, then exercise the normal recovery and dispatch path.
      naim::controller::TrainingArtifacts artifacts(store);
      sqlite3 *database = nullptr;
      Check(sqlite3_open(path.c_str(), &database) == SQLITE_OK,
            "released recovery fixture could not open its database");
      sqlite3_stmt *insert = nullptr;
      const auto plan = json{
          {"node_name", job.node_name},
          {"output_root",
           job.output_root}}.dump();
      const auto prepared =
          sqlite3_prepare_v2(database,
                             "INSERT INTO training_workspace_releases VALUES"
                             "(?1,?2,'{}','released',0)",
                             -1, &insert, nullptr);
      if (prepared == SQLITE_OK) {
        sqlite3_bind_text(insert, 1, job.id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert, 2, plan.c_str(), -1, SQLITE_TRANSIENT);
      }
      const auto inserted =
          prepared == SQLITE_OK ? sqlite3_step(insert) : prepared;
      sqlite3_finalize(insert);
      sqlite3_close(database);
      Check(inserted == SQLITE_DONE, "released recovery fixture was not saved");
      Check(call(Request("POST", "runs/" + run_id + "/blocks/work/recover",
                         {{"action", "new_attempt"}}))
                    .status_code == 200,
            "released file operation could not recover");
      service.PumpWorkflows(path, directory.string());
      const auto next = store.LoadModelTrainingJob(run_id + "-work-1");
      Check(next && !json::parse(next->training_config_json)
                         .contains("previous_output_root"),
            "a new attempt retained a released previous workspace");
      // A Controller validation failure can record an attempt ID before a
      // job or worker assignment exists. Recovery must retain this history.
      auto failed_dispatch =
          json::parse(store.LoadModelTrainingRun(run_id)->payload_json);
      auto &failed_stage = failed_dispatch["stages"][0];
      failed_stage["attempt"] = 2;
      failed_stage["manual_status"] = "failed";
      failed_stage["recovery_pending"] = false;
      failed_stage["job_ids"].push_back(run_id + "-work-2");
      failed_stage["error_message"] = "Controller rejected dispatch";
      store.UpsertModelTrainingRun({run_id, failed_dispatch.dump()});
      Check(call(Request("POST", "runs/" + run_id + "/blocks/work/recover",
                         {{"action", "new_attempt"}}))
                    .status_code == 409,
            "a missing dispatch record bypassed a live earlier attempt");
      auto stopped_next = *next;
      stopped_next.status = "failed";
      store.UpsertModelTrainingJob(stopped_next);
      const auto next_assignment =
          store
              .LoadHostAssignments("store01", std::nullopt,
                                   "training:" + next->id)
              .back();
      store.UpdateHostAssignmentStatus(next_assignment.id,
                                       naim::HostAssignmentStatus::Claimed);
      store.UpdateHostAssignmentProgress(
          next_assignment.id, json{{"report",
                                    {{"job_id", next->id},
                                     {"assignment_id", next_assignment.id},
                                     {"status", "failed"},
                                     {"gpu_count", 0}}}}
                                  .dump());
      store.UpdateHostAssignmentStatus(next_assignment.id,
                                       naim::HostAssignmentStatus::Failed);
      Check(call(Request("POST", "runs/" + run_id + "/blocks/work/recover",
                         {{"action", "new_attempt"}}))
                    .status_code == 200,
            "an unsubmitted attempt could not recover after confirmed "
            "termination");
      service.PumpWorkflows(path, directory.string());
      const auto recovered_dispatch =
          json::parse(store.LoadModelTrainingRun(run_id)->payload_json);
      Check(store.LoadModelTrainingJob(run_id + "-work-3").has_value() &&
                recovered_dispatch.at("stages")[0].at("job_ids").size() == 4,
            "recovery lost unsubmitted attempt history or did not dispatch");
    }
  }
}

void CheckNativePackageResources(const std::filesystem::path &root,
                                 const json &executor) {
  const auto directory = root / "package-import";
  std::filesystem::create_directories(directory);
  const auto path = (directory / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "store01";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.storage_role_enabled = true;
  host.capabilities_json =
      R"({"storage_root":"/storage","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
  RegisterObservedHost(store, host);
  auto compute = host;
  compute.node_name = "buildhost";
  compute.storage_role_enabled = false;
  compute.capabilities_json =
      R"({"storage_root":"/compute","runtime_capabilities":{"training_executor":1,"training_budget":1,"training_artifact_files":1}})";
  RegisterObservedHost(store, compute);
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto call = [&](const HttpRequest &request) {
    const auto response =
        client.Send(path, directory.string(), request);
    Check(response.has_value(), "package request was not routed");
    return *response;
  };
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({executor}).dump());
  auto cpu_graph =
      json{{"nodes", json::array({{{"id", "restore"},
                                   {"type", "runtime.files.prepare"},
                                   {"settings",
                                    {{"node_name", "store01"},
                                     {"parameters", json::object()}}}}})},
           {"edges", json::array()}};
  cpu_graph["nodes"].push_back(
      {{"id", "local-copy"}, {"type", "runtime.files.prepare"},
       {"settings", {{"node_name", "buildhost"}, {"parameters", json::object()}}}});
  cpu_graph["edges"].push_back({{"source", "restore"},
                                 {"sourceHandle", "data"},
                                 {"target", "local-copy"},
                                 {"targetHandle", "after"}});
  const auto draft =
      json::parse(call(Request("POST", "drafts",
                               {{"output_name", "Restore existing data"},
                                {"storage_node", "store01"},
                                {"gpu_budget_hours", 0},
                                {"graph", cpu_graph}}))
                      .body)
          .at("draft");
  Check(call(Request("POST",
                     "drafts/" + draft.at("id").get<std::string>() + "/start",
                     {{"revision", draft.at("revision")}}))
                .status_code == 202,
        "a registered file-only operation needs a nonzero GPU allowance");

  service.PumpWorkflows(path, directory.string());
  Check(store.LoadModelTrainingJobs().size() == 1,
        "an ordering connection did not wait for the source action");
  const auto preparation = store.LoadModelTrainingJobs().front();
  const auto preparation_assignment =
      store
          .LoadHostAssignments("store01", std::nullopt,
                               "training:" + preparation.id)
          .back();
  store.UpdateHostAssignmentStatus(preparation_assignment.id,
                                   naim::HostAssignmentStatus::Claimed);
  const auto prepared_output =
      json{{"artifact_contract_version", 2},
           {"kind", "dataset"},
           {"format", "fixture-records"},
           {"sha256", std::string(64, 'b')},
           {"dependencies", json::array()},
           {"size_bytes", 32},
           {"file_count", 1},
           {"path", preparation.output_root + "/data"},
           {"manifest_path", preparation.output_root + "/manifests/data.json"},
           {"manifest_relative_path", "manifests/data.json"},
           {"manifest_sha256", std::string(64, 'e')},
           {"storage_publication",
            {{"type", "files-v2"},
             {"node_name", "store01"},
             {"status", "verified"},
             {"payload_kind", "directory"},
             {"payload_relative_path",
              "training/artifacts/v2/" + std::string(64, 'b') + "/payload"},
             {"manifest_relative_path",
              "training/artifacts/manifests/" + std::string(64, 'e') + ".json"},
             {"manifest_sha256", std::string(64, 'e')},
             {"file_count", 1},
             {"size_bytes", 32}}}};
  store.UpdateHostAssignmentProgress(
      preparation_assignment.id,
      json{{"report",
            {{"job_id", preparation.id},
             {"assignment_id", preparation_assignment.id},
             {"status", "completed"},
             {"outputs",
              {{"data", prepared_output},
               {"report", {{"kind", "report"}, {"valid", true}}}}},
             {"storage_publication",
              {{"node_name", "store01"},
               {"type", "files-v2"},
               {"status", "verified"}}}}}}
          .dump());
  store.UpdateHostAssignmentStatus(preparation_assignment.id,
                                   naim::HostAssignmentStatus::Applied);
  const auto run_id = store.LoadModelTrainingRuns().front().id;
  Check(call(Request("POST", "runs/" + run_id + "/stop")).status_code == 200,
        "completed-source workflow did not stop between actions");
  service.PumpWorkflows(path, directory.string());
  service.PumpWorkflows(path, directory.string());
  const auto stopped =
      json::parse(call(Request("GET", "runs/" + run_id + "/snapshot")).body)
          .at("run");
  Check(stopped.at("status") == "stopped" &&
            stopped.at("can_continue").get<bool>() &&
            stopped.at("completed_stages") == 1 &&
            store.LoadModelTrainingJobs().size() == 1,
        "stopped workflow lost its completed source or submitted pending work");
  auto stopped_record = *store.LoadModelTrainingRun(run_id);
  auto stopped_document = json::parse(stopped_record.payload_json);
  auto registration_failure = stopped_record;
  auto failed_document = stopped_document;
  failed_document["stages"][0]["manual_status"] = "failed";
  failed_document["stages"][0]["error_message"] = "Storage receipt is missing.";
  registration_failure.payload_json = failed_document.dump();
  store.UpsertModelTrainingRun(registration_failure);
  const auto failed_payload =
      json::parse(call(Request("GET", "runs/" + run_id + "/snapshot")).body)
          .at("run");
  store.UpsertModelTrainingRun(stopped_record);
  Check(failed_payload.at("stages")[0].at("status") == "failed" &&
            failed_payload.at("completed_stages") == 0 &&
            !failed_payload.at("can_continue").get<bool>(),
        "completed worker compute hid an output registration failure");
  stopped_document["workflow_finished"] = true;
  stopped_record.payload_json = stopped_document.dump();
  store.UpsertModelTrainingRun(stopped_record);
  Check(call(Request("POST", "runs/" + run_id + "/resume")).status_code == 200 &&
            !json::parse(store.LoadModelTrainingRun(run_id)->payload_json)
                 .value("workflow_finished", true),
        "continuation did not reopen the durable workflow latch");
  service.PumpWorkflows(path, directory.string());
  Check(store.LoadModelTrainingJob(preparation.id)->status == "completed" &&
            store.LoadHostAssignments("store01", std::nullopt,
                                      "training:" + preparation.id)
                    .size() == 1 &&
            store.LoadModelTrainingJobs().size() == 2,
        "continuation repeated completed work or did not dispatch pending work");
  const auto ready_run =
      json::parse(store.LoadModelTrainingRuns().front().payload_json);
  Check(
      ready_run.at("stages")[0].at("registered_job_id") == preparation.id &&
          ready_run.at("stages")[0].at("manual_status") == "completed",
      "a completed version 2 workflow output was not registered before reuse");
  Check(!ready_run.at("stages")[1].at("job_ids").empty(),
        "the ordered action did not start after its source completed");
  const auto next_job = store.LoadModelTrainingJob(
      ready_run.at("stages")[1].at("job_ids").back().get<std::string>());
  Check(next_job.has_value() && next_job->node_name == "buildhost",
        "the ordered action did not select its own execution node");
  const auto next_config = json::parse(next_job->training_config_json);
  Check(next_config.at("executor_inputs").empty() &&
            next_config.value("executor_archives", json::array()).empty(),
        "an ordering connection transferred the source artifact as input data");
  auto legacy_output = prepared_output;
  legacy_output.erase("artifact_contract_version");
  legacy_output.erase("manifest_path");
  legacy_output.erase("manifest_relative_path");
  legacy_output.erase("manifest_sha256");
  naim::ModelTrainingRunRecord legacy_run;
  legacy_run.id = "legacy-package";
  legacy_run.payload_json =
      json{{"id", legacy_run.id},
           {"output_name", "Earlier archive import"},
           {"workflow_finished", true},
           {"stages",
            json::array(
                {{{"key", "restore"},
                  {"manual_status", "completed"},
                  {"result", {{"outputs", {{"output", legacy_output}}}}}}})}}
          .dump();
  store.UpsertModelTrainingRun(legacy_run);
  const auto artifact_resources =
      json::parse(call(Request("GET", "resources")).body).at("artifacts");
  Check(artifact_resources.size() == 1 &&
            artifact_resources[0].at("artifact_contract_version") == 2 &&
            naim::controller::TrainingArtifact(store,
                                               artifact_resources[0].at("id"))
                    .at("sha256") == prepared_output.at("sha256"),
        "a registered workflow version could not resolve from its saved "
        "artifact ID");

  auto stale_graph = cpu_graph;
  stale_graph["nodes"].push_back(
      {{"id", "old-model"},
       {"type", "artifact"},
       {"settings", {{"artifact_id", "legacy-package:restore:output"}}}});
  const auto stale_draft =
      json::parse(call(Request("POST", "drafts",
                               {{"output_name", "Stale saved resource"},
                                {"storage_node", "store01"},
                                {"gpu_budget_hours", 0},
                                {"graph", stale_graph}}))
                      .body)
          .at("draft");
  const auto job_count = store.LoadModelTrainingJobs().size();
  for (const auto *action : {"validate", "start"}) {
    const auto rejected = call(Request(
        "POST",
        "drafts/" + stale_draft.at("id").get<std::string>() + "/" + action,
        {{"revision", stale_draft.at("revision")}}));
    const auto expected_status = std::string(action) == "start" ? 422 : 200;
    Check(rejected.status_code == expected_status &&
              !json::parse(rejected.body).at("validation").at("ok").get<bool>() &&
              rejected.body.find("Import a saved training package") !=
                  std::string::npos &&
              rejected.body.find("old-model") != std::string::npos,
          "an old archive passed graph preflight as a registered artifact: " +
              rejected.body);
  }
  Check(store.LoadModelTrainingJobs().size() == job_count &&
            store.LoadModelTrainingRun(legacy_run.id)->payload_json ==
                legacy_run.payload_json,
        "saved resource preflight started work or changed earlier history");

  // Model work requires a checked local copy before its GPU lease can start.
  const auto local_assignment = store.LoadHostAssignments("buildhost", std::nullopt,
      "training:" + next_job->id).back();
  store.UpdateHostAssignmentStatus(local_assignment.id, naim::HostAssignmentStatus::Claimed);
  auto local_output = prepared_output;
  local_output["path"] = next_job->output_root + "/data";
  local_output["manifest_path"] = next_job->output_root + "/manifests/data.json";
  store.UpdateHostAssignmentProgress(local_assignment.id, json{{"report", {
      {"job_id", next_job->id}, {"assignment_id", local_assignment.id}, {"status", "completed"},
      {"outputs", {{"data", local_output}, {"report", {{"kind", "report"}, {"valid", true}}}}},
      {"storage_publication", {{"node_name", "store01"}, {"type", "files-v2"}, {"status", "verified"}}}}}}.dump());
  store.UpdateHostAssignmentStatus(local_assignment.id, naim::HostAssignmentStatus::Applied);
  service.PumpWorkflows(path, directory.string());

  // A failed native operation retains its state without reusing its assignment.
  auto native_executor = executor;
  native_executor["version"] = "2";
  auto native_train = executor.at("operations")[0];
  native_train["id"] = "train";
  native_train["category"] = "train";
  native_train["resources"]["gpu"] = true;
  native_train["inputs"] = json::array({
      {{"key", "dataset"}, {"type", "dataset"}, {"label", "Dataset"}, {"description", "Checked data."}},
      {{"key", "model"}, {"type", "model"}, {"label", "Model weights"}, {"description", "Start new optimization."}, {"required", false}},
      {{"key", "checkpoint"}, {"type", "checkpoint"}, {"label", "Native state"},
       {"description", "Continue complete state."}, {"required", false},
       {"formats", json::array({"fixture-native-v2"})}}});
  native_train["outputs"] = json::array({
      {{"key", "model"}, {"type", "model"}, {"label", "Saved model"}, {"description", "Exported weights."}},
      {{"key", "checkpoint"}, {"type", "checkpoint"}, {"label", "Saved state"},
       {"description", "Complete native training state."}, {"required", false},
       {"formats", json::array({"fixture-native-v2"})}}});
  native_executor["operations"].push_back(native_train);
  Check(naim::controller::ValidateTrainingExecutor(native_executor) == native_executor,
        "native recovery fixture did not declare a valid operation");
  store.UpsertControllerSetting("training.executors.v1", json::array({native_executor}).dump());
  const json native_graph = {{"nodes", json::array({
      {{"id", "data"}, {"type", "artifact"}, {"settings", {{"artifact_id", artifact_resources[0].at("id")}}}},
      {{"id", "training"}, {"type", "runtime.files.train"}, {"settings", {
          {"node_name", "buildhost"}, {"gpu_ids", json::array({"0"})}, {"max_minutes", 1},
          {"parameters", {{"seed", 42}}}}}}})},
      {"edges", json::array({{{"source", "data"}, {"sourceHandle", "output"},
                              {"target", "training"}, {"targetHandle", "dataset"}}})}};
  const auto native_draft = json::parse(call(Request("POST", "drafts", {
      {"output_name", "Native recovery protocol"}, {"storage_node", "store01"},
      {"gpu_budget_hours", .05}, {"graph", native_graph}})).body).at("draft");
  const auto launched_native = call(Request("POST", "drafts/" + native_draft.at("id").get<std::string>() + "/start",
      {{"revision", native_draft.at("revision")}}));
  Check(launched_native.status_code == 202, "native recovery run could not start");
  const auto native_id = json::parse(launched_native.body).at("run").at("id").get<std::string>();
  service.PumpWorkflows(path, directory.string());
  auto native_state = json::parse(store.LoadModelTrainingRun(native_id)->payload_json);
  const auto stage_for = [](const json &run) {
    return *std::find_if(run.at("stages").begin(), run.at("stages").end(),
        [](const json &stage) { return stage.at("key") == "training"; });
  };
  auto native_stage = stage_for(native_state);
  if (native_stage.at("job_ids").empty())
    throw std::runtime_error("Native fixture did not dispatch training: " + native_state.at("stages").dump());
  auto interrupted = *store.LoadModelTrainingJob(native_stage.at("job_ids").back());
  const auto original_config = json::parse(interrupted.training_config_json);
  Check(original_config.at("workflow_limit_reason") == "time_limit",
        "a fully funded action time limit was treated as exhausted GPU budget");
  const auto original_assignment = store.LoadHostAssignments("buildhost", std::nullopt,
      "training:" + interrupted.id).back();
  store.UpdateHostAssignmentStatus(original_assignment.id, naim::HostAssignmentStatus::Claimed);
  naim::controller::TrainingBudgetLedger native_ledger(path);
  native_ledger.Activate(original_config.at("gpu_lease_id"), original_assignment.id, "buildhost");
  native_ledger.Settle(original_config.at("gpu_lease_id"), original_assignment.id, 1000, "native-fixture-final");
  auto state_output = prepared_output;
  state_output["kind"] = "checkpoint";
  state_output["format"] = "fixture-native-v2";
  state_output["sha256"] = std::string(64, 'c');
  state_output["path"] = interrupted.output_root + "/native/checkpoint-5";
  state_output["manifest_path"] = interrupted.output_root + "/manifests/checkpoint.json";
  state_output["manifest_relative_path"] = "manifests/checkpoint.json";
  state_output["storage_publication"]["payload_relative_path"] =
      "training/artifacts/v2/" + std::string(64, 'c') + "/payload";
  state_output["recovery_mode"] = "full_state";
  state_output["step"] = 5;
  state_output["dependencies"] = json::array({{{"key", "dataset"}, {"kind", "dataset"},
      {"format", prepared_output.at("format")}, {"sha256", prepared_output.at("sha256")}}});
  state_output["recovery_context"] = {{"schema_version", 2}, {"framework", "fixture"},
      {"operation", original_config.at("executor_operation")},
      {"image", original_config.at("executor_manifest").at("image")},
      {"parameters", original_config.at("executor_parameters")}, {"gpu_count", 1},
      {"inputs", state_output.at("dependencies")}};
  const json failed_report = {{"job_id", interrupted.id}, {"assignment_id", original_assignment.id},
      {"status", "failed"}, {"compute_status", "failed"}, {"error_message", "Interrupted fixture"},
      {"outputs", {{"checkpoint", state_output}}},
      {"checkpoint_recovery", {{"status", "verified"}, {"mode", "full_state"}, {"step", 5}}},
      {"storage_publication", {{"type", "files-v2"}, {"node_name", "store01"}, {"status", "verified"}}}};
  store.UpdateHostAssignmentProgress(original_assignment.id, json{{"report", failed_report}}.dump());
  store.UpdateHostAssignmentStatus(original_assignment.id, naim::HostAssignmentStatus::Failed);
  interrupted.status = "failed";
  store.UpsertModelTrainingJob(interrupted);
  service.PumpWorkflows(path, directory.string());
  const auto snapshot = json::parse(call(Request("GET", "runs/" + native_id + "/snapshot")).body).at("run");
  const auto failed_stage = stage_for(snapshot);
  Check(snapshot.at("status") == "failed" && failed_stage.at("recovery_options").size() == 1 &&
            failed_stage.at("recovery_options")[0].at("compatible") == true,
        "a failed action did not expose its registered native recovery state");
  const auto original_state = store.LoadModelTrainingRun(native_id)->payload_json;
  const auto route = "runs/" + native_id + "/blocks/training/recover";
  const json selection = {{"mode", "full_state"}, {"version", state_output.at("sha256")}};
  Check(call(Request("POST", route, {{"action", "new_attempt"}, {"recovery_input", selection},
      {"settings", {{"parameters", {{"seed", 7}}}}}})).status_code == 422,
      "native recovery accepted a changed training seed");
  Check(store.LoadModelTrainingRun(native_id)->payload_json == original_state,
        "a rejected native recovery changed its graph or attempt");
  Check(call(Request("POST", route, {{"action", "new_attempt"}, {"recovery_input", selection}})).status_code == 200,
        "verified native recovery did not create a new attempt");
  const auto pending = json::parse(call(Request("POST", route, {{"action", "new_attempt"},
      {"recovery_input", selection}})).body).at("run");
  Check(stage_for(pending).at("status") == "queued" && stage_for(pending).at("attempt") == 1,
        "a repeated recovery before dispatch created another attempt or retained the failed view");
  service.PumpWorkflows(path, directory.string());
  native_state = json::parse(store.LoadModelTrainingRun(native_id)->payload_json);
  native_stage = stage_for(native_state);
  Check(native_state.at("graph") == native_graph && native_stage.at("job_ids").size() == 2,
        "native recovery changed its fixed graph or reused its attempt identity");
  const auto next_native = *store.LoadModelTrainingJob(native_stage.at("job_ids").back());
  const auto continued_config = json::parse(next_native.training_config_json);
  Check(continued_config.at("previous_output_root") == interrupted.output_root,
        "registered recovery lost the previous local output directory");
  Check(next_native.id != interrupted.id &&
            continued_config.at("gpu_lease_id") !=
                original_config.at("gpu_lease_id") &&
            continued_config.at("executor_inputs")
                    .at("checkpoint")
                    .at("sha256") == state_output.at("sha256") &&
            continued_config.at("executor_inputs").at("dataset").at("sha256") ==
                prepared_output.at("sha256") &&
            continued_config.at("executor_parameters") ==
                original_config.at("executor_parameters") &&
            native_ledger.Read(original_config.at("experiment_budget_id"))
                    .at("used_gpu_ms") == 1000 &&
            store.LoadHostAssignment(original_assignment.id)->status ==
                naim::HostAssignmentStatus::Failed,
        "native recovery lost its original state, input versions, failed "
        "receipt or GPU cost");
  Check(call(Request("POST", route, {{"action", "new_attempt"}, {"recovery_input", selection}})).status_code == 409,
        "an active native recovery could allocate a duplicate attempt");
  const auto continued_assignment = store.LoadHostAssignments("buildhost", std::nullopt,
      "training:" + next_native.id).back();
  const auto set_start_before = [&](const std::string &lease_id,
                                    std::int64_t before) {
    sqlite3 *database = nullptr;
    Check(sqlite3_open(path.c_str(), &database) == SQLITE_OK,
          "pending reservation fixture could not open its database");
    {
      naim::SqliteStatement update(
          database,
          "UPDATE training_gpu_leases SET start_before_ms=?2 WHERE id=?1");
      update.BindText(1, lease_id);
      update.BindInt64(2, before);
      update.StepDone();
    }
    sqlite3_close(database);
  };
  const auto soon = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count() +
                    30000;
  set_start_before(continued_config.at("gpu_lease_id"), soon);
  service.PumpWorkflows(path, directory.string());
  const auto renewed = native_ledger.Lease(continued_config.at("gpu_lease_id"));
  Check(renewed.at("state") == "queued" &&
            renewed.at("start_before_ms").get<std::int64_t>() > soon &&
            renewed.at("assignment_id") == continued_assignment.id &&
            store.LoadHostAssignment(continued_assignment.id)->status ==
                naim::HostAssignmentStatus::Pending &&
            native_ledger.Read(original_config.at("experiment_budget_id"))
                    .at("used_gpu_ms") == 1000,
        "a pending worker launch lost its reservation or was charged GPU time");
  auto paused_fixture =
      json::parse(store.LoadModelTrainingRun(native_id)->payload_json);
  const auto before_pause = paused_fixture;
  paused_fixture["control"] = "stopped";
  store.UpsertModelTrainingRun({native_id, paused_fixture.dump()});
  set_start_before(continued_config.at("gpu_lease_id"), soon);
  service.PumpWorkflows(path, directory.string());
  Check(native_ledger.Lease(continued_config.at("gpu_lease_id"))
                .at("start_before_ms") == soon,
        "a stopped run renewed an unclaimed GPU reservation");
  store.UpsertModelTrainingRun({native_id, before_pause.dump()});
  service.PumpWorkflows(path, directory.string());
  store.UpdateHostAssignmentStatus(continued_assignment.id, naim::HostAssignmentStatus::Claimed);
  const auto activated = native_ledger.Activate(
      continued_config.at("gpu_lease_id"), continued_assignment.id, "buildhost");
  service.PumpWorkflows(path, directory.string());
  Check(native_ledger.Lease(continued_config.at("gpu_lease_id"))
                .at("deadline_ms") == activated.at("deadline_ms"),
        "queue renewal extended an active GPU deadline");
  native_ledger.Settle(continued_config.at("gpu_lease_id"), continued_assignment.id, 2000, "continued-fixture-final");
  auto later_state = state_output;
  later_state["sha256"] = std::string(64, 'd');
  later_state["step"] = 10;
  later_state["path"] = next_native.output_root + "/native/checkpoint-10";
  later_state["manifest_path"] = next_native.output_root + "/manifests/checkpoint.json";
  later_state["storage_publication"]["payload_relative_path"] =
      "training/artifacts/v2/" + std::string(64, 'd') + "/payload";
  auto saved_model = later_state;
  saved_model["sha256"] = std::string(64, 'f');
  saved_model["kind"] = "model";
  saved_model["format"] = "fixture-model-v2";
  saved_model["path"] = next_native.output_root + "/model";
  saved_model["manifest_path"] = next_native.output_root + "/manifests/model.json";
  saved_model["manifest_relative_path"] = "manifests/model.json";
  saved_model["dependencies"] = json::array();
  saved_model.erase("step"); saved_model.erase("recovery_context"); saved_model.erase("recovery_mode");
  saved_model["storage_publication"]["payload_relative_path"] =
      "training/artifacts/v2/" + std::string(64, 'f') + "/payload";
  auto stopped_report = failed_report;
  stopped_report["job_id"] = next_native.id;
  stopped_report["assignment_id"] = continued_assignment.id;
  stopped_report["status"] = "stopped";
  stopped_report["compute_status"] = "stopped";
  stopped_report["stop_reason"] = "operator_stop";
  stopped_report.erase("error_message");
  stopped_report["outputs"] = {{"model", saved_model}, {"checkpoint", later_state}};
  store.UpdateHostAssignmentProgress(continued_assignment.id, json{{"report", stopped_report}}.dump());
  store.UpdateHostAssignmentStatus(continued_assignment.id, naim::HostAssignmentStatus::Applied);
  auto stopped_job = *store.LoadModelTrainingJob(next_native.id);
  stopped_job.status = "stopped";
  store.UpsertModelTrainingJob(stopped_job);
  service.PumpWorkflows(path, directory.string());
  auto updated_executor = native_executor;
  updated_executor["version"] = "3";
  updated_executor["image"] =
      "example.invalid/runtime@sha256:" + std::string(64, 'b');
  updated_executor["operations"].back()["parameters"]["properties"]["marker"] =
      {{"type", "string"},
       {"default", "v3"},
       {"title", "Revision marker"},
       {"description", "A new optional parameter."}};
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({updated_executor}).dump());
  const auto update_digest = naim::ComputeSha256Hex(updated_executor.dump());
  const auto version_snapshot =
      json::parse(call(Request("GET", "runs/" + native_id + "/snapshot")).body)
          .at("run");
  const auto versions = stage_for(version_snapshot).at("executor_versions");
  Check(
      versions.size() == 2 && versions[0].at("original") == true &&
          versions[1].at("sha256") == update_digest &&
          versions[1].at("compatible") == true,
      "recovery did not expose the recorded and registered executor versions: " +
          versions.dump() + "; expected update " + update_digest);
  // Connected pending actions can opt in without changing prior work or branches.
  auto pending_run = native_state;
  auto pending_block = native_graph.at("nodes")[1];
  const auto add_pending = [&](const std::string &key, bool connected) {
    auto block = pending_block;
    block["id"] = key;
    pending_run["graph"]["nodes"].push_back(block);
    pending_run["stages"].push_back({{"key", key}, {"job_ids", json::array()},
                                     {"manual_status", "pending"}});
    if (connected)
      pending_run["graph"]["edges"].push_back(
          {{"source", "training"}, {"target", key},
           {"sourceHandle", "checkpoint"}, {"targetHandle", "checkpoint"}});
  };
  add_pending("continue", true);
  add_pending("unrelated", false);
  add_pending("completed", true);
  pending_run["stages"].back()["manual_status"] = "completed";
  add_pending("started", true);
  pending_run["stages"].back()["job_ids"] = json::array({"already-started"});
  add_pending("separate-version", true);
  auto separate_executor = native_executor;
  separate_executor["version"] = "separately-selected";
  pending_run["stages"].back()["executor_manifest"] = separate_executor;
  add_pending("transitive", false);
  pending_run["graph"]["edges"].push_back(
      {{"source", "continue"}, {"target", "transitive"},
       {"sourceHandle", "checkpoint"}, {"targetHandle", "checkpoint"}});
  const auto unchanged_pending = pending_run;
  auto incompatible_pending = updated_executor;
  incompatible_pending["operations"].back()["inputs"][0]["type"] = "model";
  bool rejected_pending = false;
  try {
    naim::controller::UpdatePendingTrainingExecutors(pending_run, "training",
        native_executor, incompatible_pending, 3);
  } catch (const std::invalid_argument &) {
    rejected_pending = true;
  }
  Check(rejected_pending && pending_run == unchanged_pending,
        "an incompatible connected update changed pending work");
  auto missing_parameter = updated_executor;
  auto &pending_parameters = missing_parameter["operations"].back()["parameters"];
  pending_parameters["properties"]["required_new_value"] = {{"type", "string"}};
  pending_parameters["required"].push_back("required_new_value");
  rejected_pending = false;
  try {
    naim::controller::UpdatePendingTrainingExecutors(pending_run, "training",
        native_executor, missing_parameter, 3);
  } catch (const std::invalid_argument &) {
    rejected_pending = true;
  }
  Check(rejected_pending && pending_run == unchanged_pending,
        "a pending parameter error changed run history");
  naim::controller::UpdatePendingTrainingExecutors(pending_run, "training",
      native_executor, updated_executor, 3);
  for (const auto &stage : pending_run.at("stages")) {
    const auto key = stage.at("key").get<std::string>();
    if (key == "continue" || key == "transitive")
      Check(stage.at("executor_manifest") == updated_executor,
            "a connected pending action kept the previous executor");
    else {
      const auto previous = std::find_if(unchanged_pending.at("stages").begin(),
          unchanged_pending.at("stages").end(),
          [&](const json &value) { return value.at("key") == key; });
      Check(stage == *previous, "an unrelated or started action changed executor");
    }
  }
  Check(pending_run.at("executor_revisions").size() == 2 &&
            pending_run.at("executors") == unchanged_pending.at("executors"),
        "pending executor updates lost their separate revision history");
  // A CPU-only retry retains the computing executor, original attempt and GPU
  // cost.
  auto timeout_report = stopped_report;
  timeout_report["status"] = "failed";
  timeout_report["compute_status"] = "failed";
  store.UpdateHostAssignmentStatus(continued_assignment.id,
                                   naim::HostAssignmentStatus::Claimed);
  store.UpdateHostAssignmentProgress(continued_assignment.id,
                                     json{{"report", timeout_report}}.dump());
  store.UpdateHostAssignmentStatus(continued_assignment.id,
                                   naim::HostAssignmentStatus::Failed);
  stopped_job.status = "failed";
  store.UpsertModelTrainingJob(stopped_job);
  const auto cost_before_finalization =
      native_ledger.Read(original_config.at("experiment_budget_id"));
  const auto finalized = call(Request(
      "POST", route,
      {{"action", "finalize_result"}, {"executor_update", update_digest}}));
  Check(finalized.status_code == 200,
        "CPU result recovery could not queue: " + finalized.body);
  const auto cpu_retry = store.LoadHostAssignment(continued_assignment.id);
  const auto cpu_state =
      json::parse(store.LoadModelTrainingRun(native_id)->payload_json);
  Check(cpu_retry->status == naim::HostAssignmentStatus::Pending &&
            json::parse(cpu_retry->desired_state_json)
                    .at("result_finalization_image") ==
                updated_executor.at("image") &&
            stage_for(cpu_state).at("job_ids").size() == 2 &&
            stage_for(cpu_state).value("executor_manifest", native_executor) ==
                native_executor &&
            json::parse(store.LoadModelTrainingJob(next_native.id)
                            ->training_config_json) == continued_config &&
            native_ledger.Read(original_config.at("experiment_budget_id")) ==
                cost_before_finalization,
        "CPU result recovery changed computing provenance, inputs, attempts or "
        "GPU cost");
  Check(call(Request("POST", route,
                     {{"action", "finalize_result"},
                      {"executor_update", update_digest}}))
                .status_code == 409,
        "active CPU result verification was queued twice");
  store.UpdateHostAssignmentStatus(continued_assignment.id,
                                   naim::HostAssignmentStatus::Claimed);
  store.UpdateHostAssignmentProgress(continued_assignment.id,
                                     json{{"report", stopped_report}}.dump());
  store.UpdateHostAssignmentStatus(continued_assignment.id,
                                   naim::HostAssignmentStatus::Applied);
  stopped_job.status = "stopped";
  store.UpsertModelTrainingJob(stopped_job);
  const auto prior_revision =
      store.LoadModelTrainingRun(native_id)->payload_json;
  Check(call(Request("POST", route,
                     {{"action", "new_attempt"}, {"update_pending_executor", true}}))
                .status_code == 422,
        "pending executor updates accepted no selected version");
  Check(call(Request("POST", route,
                     {{"action", "new_attempt"},
                      {"executor_update", update_digest},
                      {"recovery_input", selection}}))
                .status_code == 422,
        "complete native state accepted an executor update");
  Check(call(Request("POST", route,
                     {{"action", "new_attempt"},
                      {"executor_update", std::string(64, '0')}}))
                .status_code == 422,
        "an unregistered executor digest was accepted");
  auto incompatible_executor = updated_executor;
  incompatible_executor["operations"].back()["outputs"][0]["type"] = "dataset";
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({incompatible_executor}).dump());
  Check(call(Request("POST", route,
                     {{"action", "new_attempt"},
                      {"executor_update",
                       naim::ComputeSha256Hex(incompatible_executor.dump())}}))
                .status_code == 422,
        "an incompatible executor output contract was accepted");
  store.UpsertControllerSetting("training.executors.v1",
                                json::array({updated_executor}).dump());
  Check(store.LoadModelTrainingRun(native_id)->payload_json == prior_revision,
        "a rejected executor update changed run history");
  Check(call(Request("POST", route,
                     {{"action", "new_attempt"},
                      {"executor_update", update_digest},
                      {"recovery_input",
                       {{"mode", "weights_only"},
                        {"version", saved_model.at("sha256")}}},
                      {"settings", {{"parameters", {{"seed", 7}}}}}}))
                .status_code == 200,
        "saved model weights could not start new optimization");
  service.PumpWorkflows(path, directory.string());
  native_state = json::parse(store.LoadModelTrainingRun(native_id)->payload_json);
  native_stage = stage_for(native_state);
  const auto fresh_record = store.LoadModelTrainingJob(native_stage.at("job_ids").back());
  Check(fresh_record.has_value(), "Updated native attempt did not dispatch: " + native_stage.dump());
  const auto fresh_job = *fresh_record;
  const auto fresh_config = json::parse(fresh_job.training_config_json);
  Check(
      native_stage.at("job_ids").size() == 3 &&
          fresh_job.id != next_native.id &&
          fresh_config.at("executor_inputs").at("model").at("sha256") ==
              saved_model.at("sha256") &&
          !fresh_config.at("executor_inputs").contains("checkpoint") &&
          fresh_config.at("executor_parameters").at("seed") == 7 &&
          fresh_config.at("executor_parameters").at("marker") == "v3" &&
          fresh_config.at("executor_manifest") == updated_executor &&
          native_state.at("executors")[0] == native_executor &&
          native_state.at("executor_revisions").size() == 2 &&
          native_state.at("executor_revisions")[0].at("purpose") == "cpu_result_verification" &&
          naim::controller::TrainingStageExecutors(native_state, "data")[0] ==
              native_executor &&
          json::parse(
              store.LoadModelTrainingJob(interrupted.id)->training_config_json)
                  .at("executor_manifest") == native_executor &&
          native_ledger.Read(original_config.at("experiment_budget_id"))
                  .at("used_gpu_ms") == 3000,
      "weights-only recovery reused optimizer state or lost earlier GPU use");
  // Older complete state selects its own recorded image after a fresh update.
  const auto fresh_assignment =
      store
          .LoadHostAssignments("buildhost", std::nullopt, "training:" + fresh_job.id)
          .back();
  native_ledger.CancelQueued(fresh_config.at("gpu_lease_id"));
  store.UpdateHostAssignmentProgress(
      fresh_assignment.id,
      json{{"report",
            {{"job_id", fresh_job.id},
             {"assignment_id", fresh_assignment.id},
             {"status", "failed"},
             {"compute_status", "failed"},
             {"error_message",
              "Updated attempt fixture stopped before launch"}}}}
          .dump());
  store.UpdateHostAssignmentStatus(fresh_assignment.id,
                                   naim::HostAssignmentStatus::Failed);
  auto failed_update = *store.LoadModelTrainingJob(fresh_job.id);
  failed_update.status = "failed";
  store.UpsertModelTrainingJob(failed_update);
  service.PumpWorkflows(path, directory.string());
  const auto reconcile_response = call(Request("POST", route, {{"action", "reconcile"}}));
  Check(reconcile_response.status_code == 202,
        "the updated attempt could not request worker reconciliation: " + reconcile_response.body);
  const auto stopped_probe = store.LoadHostAssignments("buildhost", std::nullopt,
      "training-reconcile:" + fresh_job.id).back();
  store.UpdateHostAssignmentStatus(stopped_probe.id, naim::HostAssignmentStatus::Claimed);
  store.UpdateHostAssignmentProgress(stopped_probe.id, json{{"probe", {
      {"job_id", fresh_job.id}, {"assignment_id", fresh_assignment.id},
      {"running", false}, {"state", "absent"}}}}.dump());
  store.UpdateHostAssignmentStatus(stopped_probe.id, naim::HostAssignmentStatus::Applied);
  service.PumpWorkflows(path, directory.string());
  const auto archived_options =
      stage_for(
          json::parse(
              call(Request("GET", "runs/" + native_id + "/snapshot")).body)
              .at("run"))
          .at("recovery_options");
  Check(std::any_of(archived_options.begin(), archived_options.end(),
                    [&](const json &option) {
                      return option.at("mode") == "full_state" &&
                             option.at("version") ==
                                 state_output.at("sha256") &&
                             option.at("compatible") == true &&
                             option.at("executor").at("image") ==
                                 native_executor.at("image");
                    }),
        "older native state lost its recorded executor after an update");
  const auto restore_response = call(Request("POST", route,
      {{"action", "new_attempt"}, {"recovery_input", selection}}));
  Check(restore_response.status_code == 200,
      "older complete state could not restore its original executor: " + restore_response.body);
  service.PumpWorkflows(path, directory.string());
  const auto restored_state =
      json::parse(store.LoadModelTrainingRun(native_id)->payload_json);
  const auto restored_record = store.LoadModelTrainingJob(stage_for(restored_state).at("job_ids").back());
  Check(restored_record.has_value(), "Restored native attempt did not dispatch: " + stage_for(restored_state).dump());
  const auto restored_config = json::parse(restored_record->training_config_json);
  Check(
      restored_config.at("executor_manifest") == native_executor &&
          restored_config.at("executor_parameters") ==
              original_config.at("executor_parameters") &&
          restored_config.at("executor_inputs").at("checkpoint").at("sha256") ==
              state_output.at("sha256") &&
          restored_state.at("executor_revisions").size() == 3 &&
          native_ledger.Read(original_config.at("experiment_budget_id"))
                  .at("used_gpu_ms") == 3000,
      "restoring older state changed its image, parameters, source, audit or "
      "GPU cost");

  naim::ModelTrainingJobRecord job;
  job.id = "published-reader";
  job.status = "completed";
  job.method = "ctc_calibrate";
  job.node_name = "compute";
  job.output_name = "Selected reader";
  job.output_root = "/compute/reader";
  job.training_config_json = "{}";
  store.UpsertModelTrainingJob(job);
  json report = {{"artifact_type", "asr"},
                 {"artifact_path", "/compute/reader/asr"},
                 {"storage_publication",
                  {{"node_name", "store01"},
                   {"relative_path", "training/reader.tar"},
                   {"archive_sha256", std::string(64, 'a')},
                   {"status", "verified"}}}};
  naim::HostAssignment assignment;
  assignment.node_name = "compute";
  assignment.plane_name = "training:" + job.id;
  assignment.assignment_type = "model-training-run";
  assignment.desired_generation = 1;
  assignment.status = naim::HostAssignmentStatus::Applied;
  assignment.progress_json = json{{"report", report}}.dump();
  store.EnsureHostAssignment(assignment);
  const auto packages = [&]() {
    return json::parse(call(Request("GET", "resources")).body).at("packages");
  };
  const auto available = packages();
  Check(available.size() == 1 &&
            available[0].at("id") == "native:published-reader" &&
            available[0].at("parameters").at("archive_path") ==
                "/storage/training/reader.tar" &&
            available[0].at("parameters").at("member_root") == "asr",
        "the named model package lost its storage location or selected "
        "directory");
  for (const auto *model_path : {"relative/asr", "/outside/asr"}) {
    auto bad = report;
    bad["artifact_path"] = model_path;
    assignment.desired_generation += 1;
    assignment.progress_json = json{{"report", bad}}.dump();
    store.EnsureHostAssignment(assignment);
    Check(packages().empty(),
          "an uncontained model directory became selectable");
  }
  for (const auto &change :
       json::array({json{{"relative_path", "../private.tar"}},
                    json{{"relative_path", "/outside/archive.tar"}},
                    json{{"archive_sha256", "not-a-checksum"}},
                    json{{"status", "pending"}}})) {
    auto bad = report;
    bad["storage_publication"].update(change);
    assignment.desired_generation += 1;
    assignment.progress_json = json{{"report", bad}}.dump();
    store.EnsureHostAssignment(assignment);
    Check(packages().empty(),
          "an unsafe or unpublished package became selectable");
  }
  assignment.desired_generation += 1;
  assignment.progress_json = json{{"report", report}}.dump();
  store.EnsureHostAssignment(assignment);
  job.hidden = true;
  store.UpsertModelTrainingJob(job);
  Check(packages().empty(), "a hidden result became a package source");
  job.id = "published-dataset";
  job.output_name = "Prepared speech data";
  job.hidden = false;
  job.method = "dataset_prepare";
  job.node_name = "store01";
  store.UpsertModelTrainingJob(job);
  report = {{"artifact_type", "speech_dataset"},
            {"inspection", {{"valid", true}}},
            {"dataset_artifact",
             {{"storage_node_name", "store01"},
              {"archive_path", "/storage/dataset.tar"},
              {"archive_sha256", std::string(64, 'a')},
              {"manifest_sha256", std::string(64, 'b')}}}};
  assignment.node_name = "store01";
  assignment.plane_name = "training:" + job.id;
  assignment.desired_generation = 1;
  assignment.progress_json = json{{"report", report}}.dump();
  store.EnsureHostAssignment(assignment);
  Check(packages().size() == 1 &&
            packages()[0].at("parameters").at("dataset_manifest_sha256") ==
                std::string(64, 'b'),
        "the native dataset version was not available by name");
  report["dataset_sources"] = json::array({{{"name", "linked-source"}}});
  assignment.desired_generation += 1;
  assignment.progress_json = json{{"report", report}}.dump();
  store.EnsureHostAssignment(assignment);
  Check(packages().empty(),
        "a linked mixture was offered as a self-contained archive");
}
void CheckArtifactProvenance(const std::filesystem::path &root) {
  const auto directory = root / "artifact-provenance";
  std::filesystem::create_directories(directory);
  naim::ControllerStore store((directory / "controller.sqlite").string());
  store.Initialize();
  naim::ModelTrainingJobRecord job;
  job.id = "artifact-producer";
  job.node_name = "store01";
  job.output_root = "/storage/artifact-producer";
  job.status = "completed";
  job.method = "dataset_prepare";
  job.runner_profile = "naim-executor";
  store.UpsertModelTrainingJob(job);
  for (const bool has_source : {false, true}) {
    json original = {{"kind", "dataset"}, {"format", "test-data"},
                     {"path", job.output_root + "/data"},
                     {"sha256", std::string(64, 'a')},
                     {"manifest_sha256", std::string(64, has_source ? 'b' : 'c')},
                     {"storage_publication", {{"status", "verified"}}}};
    if (has_source)
      original["source_job_id"] = "earlier-training";
    naim::HostAssignment assignment;
    assignment.node_name = job.node_name;
    assignment.plane_name = "training:" + job.id;
    assignment.assignment_type = "model-training-run";
    assignment.desired_generation = has_source ? 2 : 1;
    assignment.status = naim::HostAssignmentStatus::Applied;
    assignment.progress_json =
        json{{"report", {{"outputs", {{"output", original}}}}}}.dump();
    store.EnsureHostAssignment(assignment);
    auto projected = original;
    projected["source_job_id"] = job.id;
    const json stage = {{"key", "source"}, {"manual_status", "completed"},
                        {"job_ids", json::array({job.id})},
                        {"result", {{"outputs", {{"output", projected}}}}}};
    naim::ModelTrainingRunRecord run;
    run.id = "saved-output";
    run.payload_json = json{{"id", run.id}, {"stages", json::array({stage})}}.dump();
    store.UpsertModelTrainingRun(run);
    const auto resolved =
        naim::controller::TrainingArtifact(store, run.id + ":source:output");
    Check(resolved.value("source_job_id", std::string{}) ==
              original.value("source_job_id", std::string{}) &&
              resolved.at("manifest_sha256") == original.at("manifest_sha256"),
          "artifact routing replaced checked source provenance");
    Check(store.LoadModelTrainingRun(run.id)->payload_json == run.payload_json,
          "artifact resolution rewrote stored history");
    auto conflict = stage;
    conflict["result"]["outputs"]["output"]["sha256"] = std::string(64, 'd');
    bool rejected = false;
    try {
      naim::controller::TrainingArtifactOutput(store, conflict, "output");
    } catch (const std::exception &) {
      rejected = true;
    }
    Check(rejected, "artifact resolution ignored a different file version");
  }
}
} // namespace
int training_workflow_tests() {
  const auto catalog = naim::controller::TrainingWorkflowCatalog();
  for (const auto &block : catalog.at("blocks")) {
    const bool timer = std::any_of(block.at("fields").begin(), block.at("fields").end(),
        [](const json &field) { return field.at("key") == "max_minutes"; });
    Check(timer == (block.at("type") == "train"),
          "a completion action has a time limit, or training lost its limit");
  }
  const auto templates = naim::controller::TrainingWorkflowTemplates::Of(catalog.at("blocks"));
  Check(templates.size() == 2, "the ready workflow graphs are missing");
  for (const auto &item : templates) {
    const auto &graph = item.at("graph");
    Check(graph.at("nodes")[3].at("settings").at("learning_rate") == 0.0002 &&
              !graph.at("nodes")[2].at("settings").contains("max_minutes"),
          "a ready workflow graph does not have the default settings");
    // Only the inputs and the nodes that the operator selects are missing.
    const auto validation = naim::controller::ValidateTrainingWorkflow(graph);
    for (const auto &error : validation.at("errors"))
      Check(!error.value("block_id", std::string{}).empty(),
            "a ready workflow graph has a wrong structure: " + error.dump());
  }
  const auto completion_estimate = naim::controller::TrainingWorkflowEstimate(
      {{"nodes", json::array({{{"id", "check"}, {"type", "evaluate"},
          {"settings", {{"node_name", "compute"}, {"gpu_ids", json::array({"0"})},
                         {"max_minutes", 15}}}}})}}, json::array(), 24);
  Check(completion_estimate.at("actions")[0].at("duration_cap_minutes").is_null() &&
        completion_estimate.at("actions")[0].at("gpu_hour_cap").is_null() &&
        completion_estimate.at("actions")[0].at("completion_policy") == "until_result",
        "checks must run to completion within the shared GPU budget");
  const auto estimate = naim::controller::TrainingWorkflowEstimate(
      {{"nodes", json::array({{{"id", "train"},
                               {"type", "train"},
                               {"settings",
                                {{"node_name", "compute"},
                                 {"gpu_ids", json::array({"0", "3"})},
                                 {"max_minutes", 30},
                                 {"max_steps", 1000}}}}})},
       {"edges", json::array()}},
      json::array(), .5);
  Check(estimate.at("gpu_hour_cap") == 1 &&
            !estimate.at("budget_covers_all_caps").get<bool>() &&
            estimate.at("actions")[0].at("max_steps") == 1000 &&
            estimate.at("measurement_status") == "not_profiled",
        "resource estimate confused a duration cap, GPU count or measured "
        "performance");
  const json package = {
      {"sha256", "model-files"},
      {"workflow_result_id", "result-one"},
      {"goal", {{"passed", true}, {"actual", 21}, {"target", 20}}}};
  const json measured_check = {{"complete", true},
                               {"passed", true},
                               {"candidate_id", "model-files"},
                               {"load_verified", true}};
  auto size_check = measured_check;
  size_check["model_size_bytes"] = std::uint64_t{5} * 1024 * 1024 * 1024;
  size_check["quantization"] = "none";
  size_check["node_name"] = "training-node";
  size_check["hardware"] = {{"gpu_name", "Measured CUDA device"}};
  const auto report =
      naim::controller::TrainingModelReport(package, json::array({size_check}));
  Check(report.at("package").at("size_bytes") ==
                size_check.at("model_size_bytes") &&
            report.at("package").at("quantization") == "none" &&
            report.at("measurements")[0].at("node_name") == "training-node" &&
            !report.contains("passed"),
        "model report lost large measured sizes or granted acceptance");
  const auto unmeasured = naim::controller::TrainingModelReport(
      package, json::array({measured_check}));
  Check(unmeasured.at("package").at("size_bytes").is_null() &&
            unmeasured.at("package").at("quantization").is_null() &&
            !unmeasured.at("missing_measurements").empty(),
        "model report invented missing measurements");
  auto saved_package = package;
  saved_package["artifact_contract_version"] = 2;
  saved_package["size_bytes"] = std::uint64_t{5} * 1024 * 1024 * 1024;
  const auto saved_size = naim::controller::TrainingModelReport(
      saved_package, json::array({measured_check}));
  Check(saved_size.at("package").at("size_bytes") ==
                saved_package.at("size_bytes") &&
            saved_size.at("package").at("quantization").is_null(),
        "model report dropped the checked package size without a file list");
  saved_package.erase("artifact_contract_version");
  Check(naim::controller::TrainingModelReport(saved_package,
                                              json::array({measured_check}))
            .at("package")
            .at("size_bytes")
            .is_null(),
        "model report trusted an unchecked declared package size");
  for (const auto &change : json::array({json{{"candidate_id", "other-model"}},
                                         json{{"complete", false}},
                                         json{{"model_size_bytes", -1}}})) {
    auto bad = size_check;
    bad.update(change);
    bool rejected = false;
    try {
      naim::controller::TrainingModelReport(package, json::array({bad}));
    } catch (const std::invalid_argument &) {
      rejected = true;
    }
    Check(rejected, "model report accepted mismatched or incomplete evidence");
  }
  auto native_check = size_check;
  native_check.erase("candidate_id");
  native_check["evaluated_model_result_id"] = "result-one";
  Check(naim::controller::TrainingModelReport(package,
                                              json::array({native_check}))
                .at("measurements")
                .size() == 1,
        "model report rejected exact native measurements");
  auto current = measured_check;
  current.update({{"evidence_version", 2}, {"node_name", "gpu"},
                  {"gpu_ids", json::array({"0"})}, {"split", "test"},
                  {"dataset_manifest_sha256", "data"},
                  {"evaluation", {{"rows", 3}, {"wer", 0.1}}},
                  {"coverage", {{"source_rows", 3}, {"evaluated_rows", 3},
                                {"sampled", false}, {"overlap_rows", 0}}}});
  auto decision = measured_check;
  decision["evidence_version"] = 2;
  decision["policy"] = {{"target_node", "gpu"}};
  decision["evidence"] = {{"quality", current}, {"device", current}};
  decision["checks"] = json::array({json{{"input", "quality"}, {"passed", true},
                                         {"metric", "evaluation.wer"}, {"operator", "lte"},
                                         {"actual", 0.1}, {"target", 0.2}}});
  auto accepted = [](const json &model, const json &checks) {
    return naim::controller::TrainingModelAcceptance(model, checks)
        .at("automatic_selection_eligible").get<bool>();
  };
  Check(accepted(package, json::array({decision})),
        "current independent check did not qualify");
  Check(!accepted(package, json::array({measured_check})),
        "an old development goal granted new acceptance");
  for (const auto &bad : json::array({
           json{{"split", "validation"}}, json{{"evidence_version", 1}},
           json{{"coverage", json::object()}}, json{{"passed", false}}})) {
    auto changed = decision;
    changed["evidence"]["quality"].update(bad);
    Check(!accepted(package, json::array({changed})),
          "invalid quality evidence qualified");
  }
  auto speech = package;
  speech["max_test_wer"] = 0.2;
  speech["dataset_manifest_sha256"] = "data";
  auto accented = current;
  accented["split"] = "accented-test";
  Check(!accepted(speech, json::array({current})) &&
            accepted(speech, json::array({current, accented})),
        "speech acceptance requires both held-out tests");
  accented["evaluation"]["wer"] = 0.4;
  Check(!accepted(speech, json::array({current, accented})),
        "speech acceptance ignored excessive WER");
  auto unchecked = package;
  unchecked.erase("goal");
  unchecked["calibration"] = {{"eligible", true}};
  Check(naim::controller::TrainingModelAcceptance(unchecked,
                                                  json::array({measured_check}))
                .at("status") == "experimental",
        "loading alone accepted a model without a measured quality limit");
  auto missed = package;
  missed["goal"] = {{"passed", false}, {"actual", 19}, {"target", 20}};
  const auto experimental = naim::controller::TrainingModelAcceptance(
      missed, json::array({decision}));
  Check(experimental.at("status") == "experimental" &&
            !experimental.at("automatic_selection_eligible").get<bool>() &&
            !experimental.at("reasons").empty(),
        "missed quality goal did not retain an experimental model");
  auto failed_check = decision;
  failed_check["passed"] = false;
  Check(naim::controller::TrainingModelAcceptance(package,
                                                  json::array({failed_check}))
                .at("status") == "experimental",
        "a measured acceptance failure was treated as an execution failure");
  for (const auto &bad :
       json::array({json{{"complete", false}, {"candidate_id", "model-files"}},
                    json{{"complete", true},
                         {"candidate_id", "other-files"},
                         {"evaluated_model_result_id", "result-one"}}})) {
    bool rejected = false;
    try {
      naim::controller::TrainingModelAcceptance(package, json::array({bad}));
    } catch (const std::exception &) {
      rejected = true;
    }
    Check(rejected, "incomplete or conflicting model evidence was accepted");
  }
  auto root =
      std::filesystem::temp_directory_path() /
      ("naim-workflow-tests-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto path = (root / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  const auto owner =
      store.CreateBootstrapAdmin("operator");
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support, {});
  const naim::controller::TrainingRouteTestClient client(service);
  const auto call = [&](const HttpRequest &r) {
    const auto response =
        client.Send(path, (root / "artifacts").string(), r);
    Check(response.has_value(), "workflow request not routed");
    return *response;
  };
  const json executor = {
      {"schema_version", 1}, {"id", "files"}, {"version", "1"},
      {"label", "File input"}, {"description", "Prepare versioned files."},
      {"image", "example.invalid/files@sha256:" + std::string(64, 'a')},
      {"operations", json::array({{
          {"id", "prepare"}, {"label", "Prepare files"}, {"description", "Import checked files."},
          {"entrypoint", json::array({"python3", "/runtime/prepare.py"})},
          {"inputs", json::array()},
          {"outputs", json::array({{{"key", "data"}, {"type", "dataset"}, {"label", "Data"}, {"description", "Verified dataset."}},
                                    {{"key", "report"}, {"type", "report"}, {"label", "Report"}, {"description", "Quality report."}}})},
          {"parameters", {{"type", "object"}, {"additionalProperties", false},
                          {"properties", {{"seed", {{"type", "integer"}, {"title", "Seed"},
                              {"description", "Repeat the same sample order."}, {"minimum", 0}, {"default", 42}}}}}}},
          {"resources", {{"gpu", false}, {"min_gpu_memory_mb", 0}, {"min_host_memory_mb", 1}, {"min_disk_mb", 1}}}
      }})}};
  Check(naim::controller::ValidateTrainingExecutor(executor) == executor,
        "valid executor manifest rejected");
  CheckOptionalRecoveryModelPort();
  CheckPartialDraftUpdates(root);
  CheckMeasuredProgress(root);
  CheckSharedCompletionBudget(root, executor);
  CheckExecutorWriteEstimates(executor);
  CheckStorageCapacityAdmission(root, executor);
  CheckSkippedBranchInputs(root, executor);
  CheckStoppedFileReconciliation(root, executor);
  CheckNativePackageResources(root, executor);
  CheckArtifactProvenance(root);
  auto mutable_image = executor;
  mutable_image["image"] = "example.invalid/files:latest";
  bool mutable_rejected = false;
  try { naim::controller::ValidateTrainingExecutor(mutable_image); }
  catch (const std::exception &) { mutable_rejected = true; }
  Check(mutable_rejected, "mutable executor image accepted");
  Check(call(Request("PUT", "executors/files", executor)).status_code == 200,
        "executor registry write failed");
  const auto executor_catalogue = json::parse(call(Request("GET", "blocks")).body);
  Check(executor_catalogue.at("blocks").back().at("outputs").size() == 2,
        "executor named outputs were lost");
  auto runtime_graph = json{{"nodes", json::array({{{"id", "prepare"}, {"type", "runtime.files.prepare"},
      {"settings", {{"node_name", "storage"}, {"parameters", {{"seed", 7}}}}}}})}, {"edges", json::array()}};
  Check(naim::controller::ValidateTrainingWorkflow(runtime_graph, json::array({executor})).at("ok"),
        "valid registered operation rejected");
  auto list_executor = executor;
  auto combine = executor.at("operations")[0];
  combine["id"] = "combine";
  combine["inputs"] =
      json::array({{{"key", "sources"},
                    {"type", "dataset"},
                    {"label", "Sources"},
                    {"description", "Use all checked source datasets."},
                    {"required", true},
                    {"multiple", true}}});
  list_executor["operations"].push_back(combine);
  Check(naim::controller::ValidateTrainingExecutor(list_executor) ==
            list_executor,
        "a declared artifact-list input was rejected");
  auto list_graph = runtime_graph;
  auto second_source = list_graph["nodes"][0];
  second_source["id"] = "second";
  auto combined = second_source;
  combined["id"] = "combined";
  combined["type"] = "runtime.files.combine";
  list_graph["nodes"].push_back(second_source);
  list_graph["nodes"].push_back(combined);
  list_graph["edges"] = json::array({{{"source", "prepare"},
                                      {"sourceHandle", "data"},
                                      {"target", "combined"},
                                      {"targetHandle", "sources"}},
                                     {{"source", "second"},
                                      {"sourceHandle", "data"},
                                      {"target", "combined"},
                                      {"targetHandle", "sources"}}});
  Check(naim::controller::ValidateTrainingWorkflow(list_graph,
                                                   json::array({list_executor}))
            .at("ok"),
        "a declared input lost its second artifact connection");
  list_executor["operations"].back()["inputs"][0]["multiple"] = false;
  Check(!naim::controller::ValidateTrainingWorkflow(
             list_graph, json::array({list_executor}))
             .at("ok")
             .get<bool>(),
        "a scalar input accepted multiple artifact connections");
  list_executor["operations"].back()["inputs"][0]["multiple"] = true;
  list_graph["edges"].push_back(list_graph["edges"][0]);
  Check(!naim::controller::ValidateTrainingWorkflow(
             list_graph, json::array({list_executor}))
             .at("ok")
             .get<bool>(),
        "a duplicate artifact connection was accepted twice");
  runtime_graph["nodes"][0]["settings"]["parameters"]["seed"] = -1;
  Check(!naim::controller::ValidateTrainingWorkflow(runtime_graph, json::array({executor})).at("ok").get<bool>(),
        "executor schema range was not checked");
  runtime_graph["nodes"][0]["settings"]["parameters"]["seed"] = 7;
  runtime_graph["nodes"].push_back({{"id", "gate"}, {"type", "condition"}, {"settings", {{"metric", "rows"}}}});
  runtime_graph["edges"].push_back({{"source", "prepare"}, {"sourceHandle", "report"}, {"target", "gate"}, {"targetHandle", "report"}});
  Check(naim::controller::ValidateTrainingWorkflow(runtime_graph, json::array({executor})).at("ok"),
        "named report output rejected");
  runtime_graph["edges"][0]["sourceHandle"] = "missing";
  Check(!naim::controller::ValidateTrainingWorkflow(runtime_graph, json::array({executor})).at("ok").get<bool>(),
        "missing named output accepted");
  auto planned_executor = executor;
  planned_executor["plans"] = json::array({{
      {"id", "data"}, {"label", "Get data"}, {"description", "Generate the complete data plan."},
      {"parameters", {{"type", "object"}, {"additionalProperties", false},
          {"properties", {{"node", {{"type", "string"}, {"title", "Storage"}, {"description", "Where the data is prepared."}}}}},
          {"required", json::array({"node"})}}},
      {"graph", {{"nodes", json::array({{{"id", "prepare"}, {"type", "runtime.self.prepare"},
          {"settings", {{"node_name", {{"$input", "node"}}}, {"parameters", {{"seed", 12}}}}}}})}, {"edges", json::array()}}}
  }});
  Check(call(Request("PUT", "executors/files", planned_executor)).status_code == 200, "plan registration failed");
  Check(json::parse(call(Request("GET", "plans")).body).at("plans").at(0).at("id") == "files.data", "plan catalogue missing");
  const auto generated = call(Request("POST", "plans/files.data", {{"parameters", {{"node", "storage"}}}, {"output_name", "Generated data"}, {"gpu_budget_hours", 1}}));
  Check(generated.status_code == 201, "plan generation failed");
  const auto generated_graph = json::parse(generated.body).at("draft").at("graph");
  Check(generated_graph.at("nodes").at(0).at("type") == "runtime.files.prepare", "plan operation namespace was not resolved");
  Check(generated_graph.at("nodes").at(0).at("settings").at("node_name") == "storage", "plan input was not bound");
  Check(call(Request("POST", "plans/files.data", {{"parameters", json::object()}, {"output_name", "Invalid"}, {"gpu_budget_hours", 1}})).status_code == 422, "incomplete plan inputs were accepted");
  auto resource_executor = planned_executor;
  auto &resource_plan = resource_executor["plans"][0];
  resource_plan["parameters"] = {{"type", "object"}, {"properties", {{"model", {{"type", "string"}, {"title", "Model"}, {"description", "A registered model resource."}}}}}, {"required", json::array({"model"})}};
  resource_plan["graph"] = {{"nodes", json::array({{{"id", "model"}, {"type", "model"}, {"settings", {{"$merge", json::array({
      {{"model_id", {{"$input", "model"}}}}, {{"model_path", {{"$resource", {{"collection", "models"}, {"input", "model"}, {"pointer", "/path"}}}}}}})}}},
      {"label", {{"$context", "/experiment/output_name"}}}}})}, {"edges", json::array()}};
  const json plan_resources = {
      {"models", json::array({{{"id", "base"},
                               {"path", "/models/registered-base"},
                               {"family", "stt"}}})},
      {"experiment", {{"output_name", "Registered experiment"}}}};
  const auto bound = naim::controller::GenerateTrainingPlan(json::array({resource_executor}), "files.data", {{"model", "base"}}, plan_resources);
  Check(bound.at("graph").at("nodes").at(0).at("settings").at("model_path") == "/models/registered-base", "registered model path was not resolved");
  Check(bound.at("graph").at("nodes").at(0).at("label") == "Registered experiment", "experiment context was not resolved");
  bool missing_resource = false;
  try { naim::controller::GenerateTrainingPlan(json::array({resource_executor}), "files.data", {{"model", "missing"}}, plan_resources); }
  catch (const std::exception &) { missing_resource = true; }
  Check(missing_resource, "an unavailable model resource was accepted");
  auto &model_field = resource_plan["parameters"]["properties"]["model"];
  model_field["x-naim-resource"] = {
      {"collection", "models"},
      {"match", {{"family", json::array({"stt", "audio"})}}}};
  Check(naim::controller::GenerateTrainingPlan(
            json::array({resource_executor}), "files.data", {{"model", "base"}},
            plan_resources)
            .contains("graph"),
        "compatible model family alternatives were refused");
  model_field["x-naim-resource"]["match"]["family"] = json::array({"vision"});
  bool incompatible = false;
  try {
    naim::controller::GenerateTrainingPlan(json::array({resource_executor}),
                                           "files.data", {{"model", "base"}},
                                           plan_resources);
  } catch (const std::exception &) {
    incompatible = true;
  }
  Check(incompatible, "an incompatible model family was accepted");
  model_field.erase("x-naim-resource");
  resource_plan["parameters"]["properties"]["training"] = {
      {"type", "object"},
      {"title", "Training"},
      {"description", "Shared training settings."}};
  resource_plan["graph"]["nodes"][0]["settings"]["parameters"] = {
      {"$input", "training"},
      {"pointer", "/shared"},
      {"pick", json::array({"decoder", "batch_size", "missing"})},
      {"exclude", json::array({"batch_size"})}};
  const auto projected = naim::controller::GenerateTrainingPlan(
      json::array({resource_executor}), "files.data",
      {{"model", "base"},
       {"training",
        {{"shared",
          {{"decoder", "word_embeddings"},
           {"batch_size", 2},
           {"learning_rate", .001}}}}}},
      plan_resources);
  Check(
      projected.at("graph").at("nodes").at(0).at("settings").at("parameters") ==
          json{{"decoder", "word_embeddings"}},
      "shared input settings did not apply pointer, pick and exclude");
  if (const char *directory = std::getenv("NAIM_TEST_TRAINING_MANIFESTS_DIR")) {
    json installed = json::array();
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
      if (entry.path().extension() != ".json")
        continue;
      std::ifstream stream(entry.path());
      if (!stream) throw std::runtime_error("generated manifest fixture is missing");
      installed.push_back(naim::controller::ValidateTrainingExecutor(json::parse(stream)));
    }
    const json source_settings = {{"decoder", "word_embeddings"}, {"reader_layers", 12},
        {"reader_hidden_size", 512}, {"selection_subsets", json::array({"validation"})}};
    const json model = {{"id", "reader:first"}, {"job_id", "first"}, {"path", "/models/gemma"}, {"reader_path", "/models/reader"},
        {"node_name", "buildhost"}, {"calibrated", true}, {"dataset_id", std::string(64, 'a')}, {"training_config", source_settings}, {"calibration_config", {{"selection_subsets", json::array({"validation"})}, {"retention_limits", {{"dev-clean", .05}}}}}};
    auto reference = model; reference["id"] = "reader:reference"; reference["job_id"] = "reference";
    const json manifest_resources = {{"models", json::array({model, reference})},
        {"datasets", json::array({{{"id", "fixture-data"}, {"artifact", {{"manifest_sha256", std::string(64, 'a')}}}}})},
        {"experiment", {{"output_name", "Fixture reader"}, {"storage_node", "store01"}}}};
    for (int trials : {1, 2, 3, 4, 8}) {
      const auto generated = naim::controller::GenerateTrainingPlan(installed, "naim-files.embeddinggemma2_reader_" + std::to_string(trials),
          {{"reader", "reader:first"}, {"reference", "reader:reference"}, {"dataset", "fixture-data"}, {"node", "buildhost"}}, manifest_resources);
      const auto &nodes = generated.at("graph").at("nodes");
      const auto reader_source = std::find_if(nodes.begin(), nodes.end(), [](const json &node) { return node.at("id") == "reader"; });
      Check(reader_source->at("settings").at("source_job_id") == "first", "the generated reader lost its trained source identity");
      auto unbound = generated.at("graph");
      for (auto &node : unbound["nodes"]) if (node.at("id") == "reader") node["settings"].erase("source_job_id");
      Check(!naim::controller::ValidateTrainingWorkflow(unbound, installed).at("ok").get<bool>(), "a reader could silently resolve to its base encoder");
      const auto calibration = std::find_if(nodes.begin(), nodes.end(), [](const json &node) { return node.at("id") == "trial-1-calibration"; });
      Check(calibration->at("settings").at("retention_limits").at("dev-clean") == .05, "saved calibration retention limits were lost");
      const auto validation = naim::controller::ValidateTrainingWorkflow(generated.at("graph"), installed);
      if (!validation.at("ok").get<bool>()) throw std::runtime_error("generated speech plan is invalid: " + validation.dump());
    }
    auto framework_resources = manifest_resources;
    framework_resources["artifacts"] =
        json::array({{{"id", "saved-records"},
                      {"kind", "dataset"},
                      {"format", "naim-records-v1"}},
                     {{"id", "saved-speech"},
                      {"kind", "dataset"},
                      {"format", "naim-speech-dataset-v1"}},
                     {{"id", "saved-model"}, {"kind", "model"}}});
    for (const auto &framework : installed) {
      if (framework.at("id") == "naim-files")
        continue;
      framework_resources["artifacts"][2]["family"] =
          framework.at("families")[0];
      for (const auto &plan : framework.value("plans", json::array())) {
        json values = {{"storage", "store01"},
                       {"node", "buildhost"},
                       {"gpus", json::array({"0"})},
                       {"training", json::object()},
                       {"quality_metric", "evaluation.loss"},
                       {"quality_target", .2}};
        const auto &fields = plan.at("parameters").at("properties");
        const bool step_limited = fields.at("training")
                                      .at("properties")
                                      .contains("max_steps");
        if (step_limited)
          values["training"]["max_steps"] = 20;
        if (fields.at("quality_metric").contains("default"))
          values["quality_metric"] = fields.at("quality_metric").at("default");
        if (fields.contains("dataset_source"))
          values.update({{"dataset_source_type", "huggingface"},
                         {"dataset_source", "fixture/data"},
                         {"preparation", json::object()}});
        if (fields.contains("model_source"))
          values["model_source"] = "fixture/model";
        for (auto field = fields.begin(); field != fields.end(); ++field)
          if (field.value().value("x-naim-resource", json::object())
                  .value("match", json::object())
                  .value("kind", std::string{}) == "model")
            values[field.key()] = "saved-model";
        if (fields.contains("dataset_artifact"))
          values["dataset_artifact"] = framework.at("id") == "naim-speech"
                                           ? "saved-speech"
                                           : "saved-records";
        for (auto field = values.begin(); field != values.end();)
          if (!fields.contains(field.key()))
            field = values.erase(field);
          else
            ++field;
        if (framework.at("id") == "naim-tabular")
          values["training"]["feature_columns"] = json::array({"feature"});
        const auto id = framework.at("id").get<std::string>() + "." +
                        plan.at("id").get<std::string>();
        const auto generated = naim::controller::GenerateTrainingPlan(
            installed, id, values, framework_resources);
        const auto validation = naim::controller::ValidateTrainingWorkflow(
            generated.at("graph"), installed);
        if (!validation.at("ok").get<bool>())
          throw std::runtime_error("generated framework plan is invalid: " +
                                   id + " " + validation.dump());
        if (step_limited) {
          const auto estimate = naim::controller::TrainingWorkflowEstimate(
              generated.at("graph"), installed, 100);
          const auto action = std::find_if(
              estimate.at("actions").begin(), estimate.at("actions").end(),
              [](const json &value) { return value.at("block_id") == "train"; });
          Check(action != estimate.at("actions").end() &&
                    action->at("max_steps") == 20,
                "registered training lost its step limit in the estimate");
        }
      }
    }
  }
  store.DeleteControllerSetting("training.executors.v1");
  json graph = {{"nodes", json::array({{{"id", "model"},
                                        {"type", "model"},
                                        {"settings",
                                         {{"model_id", "base"},
                                          {"model_path", "/models/base"}}}}})},
                {"edges", json::array()}};
  Check(naim::controller::ValidateTrainingWorkflow(graph).at("ok"),
        "valid source graph rejected");
  auto calibration_grid = graph;
  calibration_grid["nodes"].push_back(
      {{"id", "grid-data"},
       {"type", "dataset"},
       {"settings", {{"job_id", "checked-data"}}}});
  calibration_grid["nodes"].push_back(
      {{"id", "grid-calibration"},
       {"type", "calibrate"},
       {"settings",
        {{"node_name", "compute"},
         {"gpu_ids", {"0"}},
         {"selection_subsets", {"validation"}}}}});
  calibration_grid["edges"] = json::array({{{"source", "model"},
                                            {"target", "grid-calibration"},
                                            {"targetHandle", "model"}},
                                           {{"source", "grid-data"},
                                            {"target", "grid-calibration"},
                                            {"targetHandle", "dataset"}}});
  Check(naim::controller::ValidateTrainingWorkflow(calibration_grid).at("ok"),
        "the default zero-control calibration grid was rejected");
  for (const auto &biases : json::array(
           {json::array(), json::array({-.75, -.5}), json::array({0, 0.0}),
            json::array({0, 10.1}), json::array({0, true})})) {
    calibration_grid["nodes"].back()["settings"]["blank_bias_candidates"] =
        biases;
    Check(!naim::controller::ValidateTrainingWorkflow(calibration_grid)
               .at("ok")
               .get<bool>(),
          "an invalid calibration grid passed preflight");
  }
  json maximum_grid = json::array();
  for (int i = -10; i <= 10; ++i)
    maximum_grid.push_back(i / 10.0);
  calibration_grid["nodes"].back()["settings"]["blank_bias_candidates"] =
      maximum_grid;
  Check(naim::controller::ValidateTrainingWorkflow(calibration_grid).at("ok"),
        "a valid 21-point zero-control grid was rejected");
  calibration_grid["nodes"]
      .back()["settings"]["blank_bias_candidates"]
      .push_back(2);
  Check(!naim::controller::ValidateTrainingWorkflow(calibration_grid)
             .at("ok")
             .get<bool>(),
        "a 22-point calibration grid passed preflight");

  auto bad = graph;
  bad["nodes"].push_back(bad["nodes"][0]);
  Check(!naim::controller::ValidateTrainingWorkflow(bad).at("ok").get<bool>(),
        "duplicate block accepted");
  auto diagnostic = graph;
  diagnostic["nodes"].push_back({{"id", "dataset"}, {"type", "dataset"}, {"settings", {{"job_id", "prepared"}}}});
  diagnostic["nodes"].push_back({{"id", "audit"}, {"type", "audit"}, {"settings", {
      {"node_name", "compute"}, {"gpu_ids", json::array({"0"})}, {"audit_sources", json::array({"ami"})}}}});
  diagnostic["edges"] = json::array({{{"source", "model"}, {"target", "audit"}, {"targetHandle", "model"}},
      {{"source", "dataset"}, {"target", "audit"}, {"targetHandle", "dataset"}}});
  Check(naim::controller::ValidateTrainingWorkflow(diagnostic).at("ok"),
        "valid diagnostic audit graph rejected");
  diagnostic["nodes"][2]["settings"]["audit_sources"] = json::array({json::array()});
  Check(!naim::controller::ValidateTrainingWorkflow(diagnostic).at("ok").get<bool>(),
        "invalid nested source list accepted");
  auto create = call(Request("POST", "drafts",
                             {{"output_name", "Workflow test"},
                              {"operator_username", "operator"},
                              {"graph", graph},
                              {"gpu_budget_hours", 0}}));
  Check(create.status_code == 201, "draft not created");
  auto draft = json::parse(create.body).at("draft");
  const auto id = draft.at("id").get<std::string>();
  draft["output_name"] = "Saved workflow";
  auto saved = call(Request("PATCH", "drafts/" + id, draft));
  Check(saved.status_code == 200, "draft update failed");
  Check(call(Request("PATCH", "drafts/" + id, draft)).status_code == 409,
        "stale draft overwrote newer version");
  draft = json::parse(saved.body).at("draft");
  auto start = call(Request("POST", "drafts/" + id + "/start",
                            {{"revision", draft.at("revision")}}));
  Check(start.status_code == 202, "workflow not launched");
  auto run = json::parse(start.body).at("run");
  Check(run.at("budget").at("limit_hours") == 0,
        "a file-only graph cannot use a zero GPU-hour allowance");
  Check(run.at("operator").at("username") == "operator" &&
            run.at("notifications").at("user_id") == owner.id,
        "responsible user did not receive run control and notifications");
  const auto run_id = run.at("id").get<std::string>();
  auto again = call(Request("POST", "drafts/" + id + "/start",
                            {{"revision", draft.at("revision")}}));
  Check(json::parse(again.body).at("run").at("id") == run_id,
        "duplicate start created a different run");
  const auto subscription = call(Request(
      "PUT", "runs/" + run_id + "/notifications",
      {{"enabled", true}, {"events", json::array({"progress", "completed"})}}));
  Check(subscription.status_code == 200 &&
            json::parse(subscription.body).at("user_id") == owner.id,
        "notification change lost the responsible user");
  service.PumpWorkflows(path, (root / "artifacts").string());
  naim::controller::TrainingService restarted(support, {});
  restarted.PumpWorkflows(path, (root / "artifacts").string());
  const auto result = call(Request("GET", "runs/" + run_id + "/snapshot"));
  run = json::parse(result.body).at("run");
  Check(run.at("status") == "completed", "source block not executed");
  Check(run.at("stages")[0].at("result").at("model_path") == "/models/base",
        "source binding lost");
  int completed = 0;
  for (const auto &e : store.LoadEvents())
    if (e.category == "training" && e.event_type == "completed")
      ++completed;
  Check(completed == 1, "completed event duplicated after restart");
  // Validate type and cycle errors before any assignment can be created.
  auto catalogue = naim::controller::TrainingWorkflowCatalog();
  auto block = [&](const std::string &key, const std::string &type) {
    json settings = json::object();
    for (const auto &d : catalogue.at("blocks"))
      if (d.at("type") == type)
        for (const auto &f : d.at("fields"))
          settings[f.at("key").get<std::string>()] = f.at("default");
    return json{{"id", key}, {"type", type}, {"settings", settings}};
  };
  auto train = block("train", "train");
  train["settings"]["node_name"] = "compute";
  train["settings"]["gpu_ids"] = {"0"};
  bad = graph;
  bad["nodes"].push_back(train);
  bad["edges"].push_back(
      {{"source", "model"}, {"target", "train"}, {"targetHandle", "dataset"}});
  Check(!naim::controller::ValidateTrainingWorkflow(bad).at("ok").get<bool>(),
        "incompatible input accepted");
  // Assignment insertion is atomic and never supersedes the retained execution.
  naim::HostAssignment assignment;
  assignment.node_name = "compute";
  assignment.plane_name = "training:stable-job";
  assignment.assignment_type = "model-training-run";
  assignment.desired_generation = 1;
  assignment.desired_state_json = "{}";
  const auto first = store.EnsureHostAssignment(assignment);
  const auto second = store.EnsureHostAssignment(assignment);
  Check(first == second, "idempotent dispatch created duplicate assignment");
  Check(
      store.LoadHostAssignments("compute", std::nullopt, "training:stable-job")
              .size() == 1,
      "duplicate assignment retained");
  // A complete managed path dispatches preparation before compute and bounds
  // compute by one shared budget. The worker reports below are execution
  // fixtures.
  naim::RegisteredHostRecord host;
  host.node_name = "compute";
  host.capabilities_json =
      R"({"storage_root":"/compute","runtime_capabilities":{"training_budget":1}})";
  host.registration_state = "registered";
  host.session_state = "connected";
  RegisterObservedHost(store, host);
  naim::ModelTrainingJobRecord source;
  source.id = "verified-source";
  source.status = "completed";
  source.method = "dataset_prepare";
  source.node_name = "store01";
  source.output_root = "/storage/dataset";
  source.progress_store_path = (root / "source-progress").string();
  source.training_config_json = "{}";
  store.UpsertModelTrainingJob(source);
  json dataset = {{"dataset_artifact",
                   {{"version", "v1"},
                    {"storage_node_name", "store01"},
                    {"archive_path", "/storage/data.tar"},
                    {"archive_sha256", "archive"},
                    {"manifest_sha256", "manifest"}}},
                  {"inspection", {{"valid", true}}},
                  {"dataset_path", "/storage/dataset"}};
  naim::HostAssignment source_assignment;
  source_assignment.node_name = "store01";
  source_assignment.plane_name = "training:verified-source";
  source_assignment.assignment_type = "model-training-run";
  source_assignment.desired_generation = 1;
  source_assignment.progress_json = json{{"report", dataset}}.dump();
  source_assignment.status = naim::HostAssignmentStatus::Applied;
  store.EnsureHostAssignment(source_assignment);
  const auto resources = json::parse(call(Request("GET", "resources")).body);
  Check(
      resources.at("datasets").size() == 1 &&
          resources.at("datasets")[0].at("artifact").at("storage_node_name") ==
              "store01",
      "verified storage dataset is absent from operator resources");
  naim::ModelTrainingJobRecord reader;
  reader.id = "previous-reader";
  reader.status = "completed";
  reader.method = "ctc_head";
  reader.node_name = "compute";
  reader.base_model_path = "/models/base";
  reader.output_root = "/compute/reader";
  reader.training_config_json =
      json{{"dataset_artifact", dataset.at("dataset_artifact")},
           {"dataset_root", "/compute/verified-cache"}}
          .dump();
  store.UpsertModelTrainingJob(reader);
  auto reader_assignment = source_assignment;
  reader_assignment.id = 0;
  reader_assignment.node_name = "compute";
  reader_assignment.plane_name = "training:previous-reader";
  reader_assignment.progress_json =
      json{{"report", {{"artifact_path", "/compute/reader/asr"}, {"complete", true}, {"model_size_bytes", 5000000000ULL}, {"quantization", "none"}}}}.dump();
  store.EnsureHostAssignment(reader_assignment);
  graph["nodes"][0]["settings"]["source_job_id"] = reader.id;
  auto preparation = block("inputs", "verify");
  preparation["settings"]["node_name"] = "compute";
  preparation["advanced"]["dataset_version"] = "stale-version";
  auto dataset_block = block("data", "dataset");
  dataset_block["settings"]["job_id"] = "verified-source";
  train["settings"]["node_name"] = "compute";
  train["settings"]["method"] = "ctc_head";
  train["advanced"]["min_free_disk_bytes"] = 100ULL * 1024 * 1024 * 1024;
  json pipeline = {{"nodes", json::array({graph["nodes"][0], dataset_block,
                                          preparation, train})},
                   {"edges", json::array({{{"source", "data"},
                                           {"target", "inputs"},
                                           {"targetHandle", "dataset"}},
                                          {{"source", "inputs"},
                                           {"target", "train"},
                                           {"targetHandle", "dataset"}},
                                          {{"source", "model"},
                                           {"target", "train"},
                                           {"targetHandle", "model"}}})}};
  auto evaluation = block("evaluation", "evaluate");
  evaluation["settings"]["node_name"] = "compute";
  evaluation["settings"]["gpu_ids"] = {"0"};
  auto evaluation_graph = pipeline;
  evaluation_graph["nodes"].push_back(evaluation);
  evaluation_graph["edges"].push_back({{"source", "train"},
                                       {"target", "evaluation"},
                                       {"targetHandle", "model"}});
  evaluation_graph["edges"].push_back({{"source", "inputs"},
                                       {"target", "evaluation"},
                                       {"targetHandle", "dataset"}});
  Check(naim::controller::ValidateTrainingWorkflow(evaluation_graph)
            .at("ok")
            .get<bool>(),
        "valid evaluation graph rejected");
  auto release_graph = evaluation_graph;
  release_graph["nodes"].push_back(
      {{"id", "release"},
       {"type", "release_workspaces"},
       {"settings",
        {{"enabled", true},
         {"options", {{"source_run", ""}}}}}});
  release_graph["edges"].push_back({{"source", "evaluation"},
                                    {"target", "release"},
                                    {"sourceHandle", "report"},
                                    {"targetHandle", "after"}});
  Check(naim::controller::ValidateTrainingWorkflow(release_graph)
            .at("ok")
            .get<bool>(),
        "a terminal workspace release rejected fully ordered actions");
  auto cleanup_graph = release_graph;
  cleanup_graph["nodes"].push_back({{"id", "cleanup"}, {"type", "cleanup_artifacts"},
                                    {"settings", {{"enabled", true}, {"execute", false}}}});
  cleanup_graph["edges"].push_back({{"source", "release"}, {"target", "cleanup"},
                                    {"sourceHandle", "report"}, {"targetHandle", "after"}});
  cleanup_graph["edges"].push_back({{"source", "train"}, {"target", "cleanup"},
                                    {"sourceHandle", "model"}, {"targetHandle", "keep"}});
  Check(naim::controller::ValidateTrainingWorkflow(cleanup_graph).at("ok").get<bool>(),
        "checked canonical cleanup could not follow workspace release");
  auto early_release = release_graph;
  early_release["edges"].erase(early_release["edges"].end() - 1);
  Check(!naim::controller::ValidateTrainingWorkflow(early_release)
             .at("ok")
             .get<bool>(),
        "workspace release could run before its action consumers");
  auto nonterminal_release = release_graph;
  nonterminal_release["nodes"].push_back({{"id", "later"},
                                          {"type", "release_workspaces"},
                                          {"settings", {{"enabled", false}}}});
  nonterminal_release["edges"].push_back({{"source", "release"},
                                          {"target", "later"},
                                          {"sourceHandle", "report"},
                                          {"targetHandle", "after"}});
  Check(!naim::controller::ValidateTrainingWorkflow(nonterminal_release)
             .at("ok")
             .get<bool>(),
        "workspace release accepted downstream actions");
  const json maintenance_graph = {
      {"nodes",
       json::array(
           {{{"id", "release"},
             {"type", "release_workspaces"},
             {"settings",
              {{"enabled", true},
               {"options",
                {{"source_run", "completed-source"}}}}}}})},
      {"edges", json::array()}};
  Check(naim::controller::ValidateTrainingWorkflow(maintenance_graph)
            .at("ok")
            .get<bool>(),
        "a standalone maintenance graph required new model computation");
  const auto release_draft =
      json::parse(call(Request("POST", "drafts",
                               {{"output_name", "Preflight workspace release"},
                                {"graph", release_graph},
                                {"gpu_budget_hours", 1}}))
                      .body)
          .at("draft");
  const auto release_check =
      json::parse(
          call(Request("POST",
                       "drafts/" + release_draft.at("id").get<std::string>() +
                           "/validate",
                       {{"revision", release_draft.at("revision")}}))
              .body)
          .at("validation");
  Check(std::any_of(release_check.at("errors").begin(),
                    release_check.at("errors").end(),
                    [](const json &error) {
                      return error.value("block_id", std::string{}) ==
                                 "release" &&
                             error.at("message").get<std::string>().find(
                                 "checked workspace release") !=
                                 std::string::npos;
                    }),
        "unsupported worker release was not reported before starting GPU "
        "actions");
  evaluation_graph["nodes"].back()["settings"]["split"] = "../outside";
  Check(!naim::controller::ValidateTrainingWorkflow(evaluation_graph)
             .at("ok")
             .get<bool>(),
        "evaluation split accepted path traversal");
  const auto unfunded =
      json::parse(call(Request("POST", "drafts",
                               {{"output_name", "Unfunded GPU work"},
                                {"graph", pipeline},
                                {"gpu_budget_hours", 0}}))
                      .body)
          .at("draft");
  const auto zero_gpu =
      json::parse(
          call(Request("POST",
                       "drafts/" + unfunded.at("id").get<std::string>() +
                           "/validate",
                       {{"revision", unfunded.at("revision")}}))
              .body)
          .at("validation");
  Check(!zero_gpu.at("ok").get<bool>(),
        "GPU actions accepted a zero GPU-hour budget");
  auto pipeline_draft =
      json::parse(call(Request("POST", "drafts",
                               {{"output_name", "Managed training"},
                                {"graph", pipeline},
                                {"gpu_budget_hours", .02}}))
                      .body)
          .at("draft");
  auto launched = call(Request(
      "POST", "drafts/" + pipeline_draft.at("id").get<std::string>() + "/start",
      {{"revision", pipeline_draft.at("revision")}}));
  Check(launched.status_code == 202, "managed plan did not launch");
  auto managed = json::parse(launched.body).at("run");
  const auto managed_id = managed.at("id").get<std::string>();
  auto stage_job = [&](const std::string &key) {
    auto state =
        json::parse(store.LoadModelTrainingRun(managed_id)->payload_json);
    for (const auto &stage : state["stages"])
      if (stage["key"] == key && !stage["job_ids"].empty())
        return stage["job_ids"].back().get<std::string>();
    return std::string{};
  };
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto source_state = json::parse(store.LoadModelTrainingRun(managed_id)->payload_json);
  for (const auto &stage : source_state.at("stages"))
    if (stage.at("key") == "model")
      Check(stage.at("result").value("complete", false) &&
            stage.at("result").at("model_size_bytes") == 5000000000ULL &&
            stage.at("result").at("quantization") == "none", "the saved reader lost its measurement or file metadata");
  const auto preparation_id = stage_job("inputs");
  Check(!preparation_id.empty() && stage_job("train").empty(),
        "GPU job started before preparation completed");
  const auto input_job = *store.LoadModelTrainingJob(preparation_id);
  Check(json::parse(input_job.training_config_json).at("dataset_version") ==
            "v1",
        "imported metadata replaced the selected dataset version");
  Check(json::parse(input_job.training_config_json).at("dataset_root") ==
            "/compute/verified-cache",
        "verified local input replica was copied to a new cache");
  Check(json::parse(input_job.training_config_json).at("gpu_ids").empty(),
        "input preparation allocated GPUs");
  auto finish = [&](const std::string &job_id, json report,
                    naim::HostAssignmentStatus status) {
    auto job = *store.LoadModelTrainingJob(job_id);
    const auto assignments = store.LoadHostAssignments(
        job.node_name, std::nullopt, "training:" + job_id);
    const auto original = assignments.back();
    report["assignment_id"] = original.id;
    report["job_id"] = job_id;
    store.UpdateHostAssignmentStatus(original.id,
                                     naim::HostAssignmentStatus::Claimed,
                                     "worker fixture started");
    const auto config = json::parse(job.training_config_json);
    if (config.contains("gpu_lease_id")) {
      naim::controller::TrainingBudgetLedger ledger(path);
      const auto lease_id = config.at("gpu_lease_id").get<std::string>();
      if (ledger.Lease(lease_id).at("state") == "queued")
        ledger.Activate(lease_id, original.id, job.node_name);
      if (ledger.Lease(lease_id).at("state") == "active")
        ledger.Settle(lease_id, original.id,
                      static_cast<std::int64_t>(
                          std::ceil(report.value("elapsed_seconds", 0.0) *
                                    config.at("gpu_ids").size() * 1000)),
                      "worker-fixture/" + std::to_string(original.id));
    }
    store.UpdateHostAssignmentProgress(original.id,
                                       json{{"report", report}}.dump());
    store.UpdateHostAssignmentStatus(original.id, status,
                                     "worker fixture acknowledged outcome");
    job.status = report.value("status", std::string("completed"));
    store.UpsertModelTrainingJob(job);
    return original.id;
  };
  auto prepared_report = dataset;
  prepared_report["status"] = "completed";
  prepared_report["verified_node"] = "compute";
  prepared_report["elapsed_seconds"] = 5;
  prepared_report["gpu_count"] = 0;
  finish(preparation_id, prepared_report, naim::HostAssignmentStatus::Applied);
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto training_id = stage_job("train");
  Check(!training_id.empty(), "ready training block was not dispatched");
  const auto training = *store.LoadModelTrainingJob(training_id);
  const auto cfg = json::parse(training.training_config_json);
  Check(training.base_model_path == "/models/base" &&
            cfg.at("initial_reader_path") == "/compute/reader/asr",
        "reader continuation confused encoder and exported model paths");
  Check(cfg.at("max_runtime_seconds").get<double>() <= 72.01,
        "shared budget did not cap block time");
  service.PumpWorkflows(path, (root / "artifacts").string());
  Check(store.LoadHostAssignments("compute", std::nullopt,
                                  "training:" + training_id)
                .size() == 1,
        "pump duplicated the live assignment");
  auto hourly = *store.LoadModelTrainingRun(managed_id);
  auto hourly_payload = json::parse(hourly.payload_json);
  hourly_payload["next_progress_at"] = 0;
  hourly.payload_json = hourly_payload.dump();
  store.UpsertModelTrainingRun(hourly);
  service.PumpWorkflows(path, (root / "artifacts").string());
  service.PumpWorkflows(path, (root / "artifacts").string());
  int progress_events = 0;
  for (const auto &event : store.LoadEvents())
    if (event.category == "training" && event.event_type == "progress")
      ++progress_events;
  Check(progress_events == 1,
        "hourly review missing or repeated before the next hour");
  auto stale = *store.LoadModelTrainingJob(training_id);
  stale.status = "failed";
  store.UpsertModelTrainingJob(stale);
  const auto original_training =
      store
          .LoadHostAssignments("compute", std::nullopt,
                               "training:" + training_id)
          .back();
  store.UpdateHostAssignmentStatus(original_training.id,
                                   naim::HostAssignmentStatus::Failed,
                                   "simulated controller metadata loss");
  auto reconciliation =
      call(Request("POST", "runs/" + managed_id + "/blocks/train/recover",
                   {{"action", "reconcile"}}));
  Check(reconciliation.status_code == 202, "worker probe was not queued");
  const int probe_id =
      json::parse(reconciliation.body).at("probe_assignment_id");
  store.UpdateHostAssignmentStatus(
      probe_id, naim::HostAssignmentStatus::Claimed, "worker probe started");
  store.UpdateHostAssignmentProgress(
      probe_id, json{{"probe",
                      {{"job_id", training_id},
                       {"assignment_id", original_training.id},
                       {"running", true},
                       {"state", "running"}}}}
                    .dump());
  store.UpdateHostAssignmentStatus(
      probe_id, naim::HostAssignmentStatus::Applied, "worker probe completed");
  service.PumpWorkflows(path, (root / "artifacts").string());
  Check(store.LoadModelTrainingJob(training_id)->status == "running",
        "worker confirmation did not restore the original job");
  Check(store.LoadHostAssignments("compute", std::nullopt,
                                  "training:" + training_id)
                .size() == 1,
        "worker reconciliation duplicated compute");
  json retained = {{"status", "failed"},
                   {"compute_status", "stopped"},
                   {"stop_reason", "time_limit"},
                   {"error_message", "saved output upload failed"},
                   {"elapsed_seconds", 10},
                   {"gpu_count", 1},
                   {"artifact_path", "/compute/model/asr"},
                   {"artifact_type", "asr"},
                   {"storage_publication",
                    {{"node_name", "store01"}, {"status", "failed"}}}};
  const auto retained_id =
      finish(training_id, retained, naim::HostAssignmentStatus::Failed);
  service.PumpWorkflows(path, (root / "artifacts").string());
  auto retry =
      call(Request("POST", "runs/" + managed_id + "/blocks/train/recover",
                   {{"action", "retry_transfer"}}));
  Check(retry.status_code == 200, "retained publication could not retry");
  const auto retry_run = json::parse(retry.body).at("run");
  for (const auto &stage : retry_run.at("stages"))
    if (stage.at("key") == "train")
      Check(stage.value("error_message", std::string{}).empty(),
            "publication retry retained the previous failure alert");
  Check(store.LoadHostAssignment(retained_id)->status ==
            naim::HostAssignmentStatus::Pending,
        "publication retry did not use original assignment");
  service.PumpWorkflows(path, (root / "artifacts").string());
  auto after_retry =
      json::parse(store.LoadModelTrainingRun(managed_id)->payload_json);
  Check(after_retry["budget"]["used_hours"].get<double>() > .0027 &&
            after_retry["budget"]["reserved_hours"].get<double>() == 0,
        "publication retry changed compute cost or reserved GPUs");
  retained["compute_status"] = "completed";
  retained["storage_publication"]["status"] = "publishing";
  finish(training_id, retained, naim::HostAssignmentStatus::Failed);
  service.PumpWorkflows(path, (root / "artifacts").string());
  Check(call(Request("POST", "runs/" + managed_id + "/blocks/train/recover",
                     {{"action", "retry_transfer"}}))
                .status_code == 200,
        "lease expiry during retained publication could not retry transfer");
  Check(store.LoadHostAssignment(retained_id)->status ==
            naim::HostAssignmentStatus::Pending,
        "interrupted transfer must reuse its original assignment");
  retained["compute_status"] = "stopped";
  retained["status"] = "stopped";
  retained.erase("error_message");
  retained["stop_reason"] = "time_limit";
  retained["storage_publication"]["status"] = "verified";
  finish(training_id, retained, naim::HostAssignmentStatus::Applied);
  service.PumpWorkflows(path, (root / "artifacts").string());
  auto completed_run =
      json::parse(call(Request("GET", "runs/" + managed_id + "/snapshot")).body)
          .at("run");
  Check(completed_run.at("status") == "completed",
        "managed full path did not complete");
  for (const auto &stage : completed_run.at("stages"))
    if (stage.at("key") == "train")
      Check(stage.value("error_message", std::string{}).empty(),
            "completed publication retained the previous failure alert");
  Check(store.LoadHostAssignments("compute", std::nullopt,
                                  "training:" + training_id)
                .size() == 1,
        "publication retry repeated compute");

  // A failed action can use a repaired runtime without changing completed work.
  store.UpsertControllerSetting("training_workflow_image", "runtime-original");
  const auto recovery_draft = json::parse(call(Request(
      "POST", "drafts", {{"output_name", "Runtime recovery"},
                          {"graph", pipeline}, {"gpu_budget_hours", .02}})).body).at("draft");
  const auto recovery_run = json::parse(call(Request(
      "POST", "drafts/" + recovery_draft.at("id").get<std::string>() + "/start",
      {{"revision", recovery_draft.at("revision")}})).body).at("run");
  const auto recovery_id = recovery_run.at("id").get<std::string>();
  auto recovery_job = [&] {
    const auto payload = json::parse(store.LoadModelTrainingRun(recovery_id)->payload_json);
    for (const auto &stage : payload.at("stages"))
      if (stage.at("key") == "inputs" && !stage.at("job_ids").empty())
        return stage.at("job_ids").back().get<std::string>();
    return std::string{};
  };
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto failed_input = recovery_job();
  Check(!failed_input.empty(), "recovery input action not dispatched");
  finish(failed_input, {{"status", "failed"}, {"compute_status", "failed"},
                        {"gpu_count", 0}, {"elapsed_seconds", 2}},
         naim::HostAssignmentStatus::Failed);
  service.PumpWorkflows(path, (root / "artifacts").string());
  store.UpsertControllerSetting("training_workflow_image", "");
  Check(call(Request("POST", "runs/" + recovery_id + "/blocks/inputs/recover",
                     {{"action", "new_attempt"}, {"use_current_runtime", true}})).status_code == 200,
        "missing runtime setting blocked recovery with the original image");
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto unchanged_input = recovery_job();
  Check(json::parse(store.LoadModelTrainingJob(unchanged_input)->training_config_json).at("training_image") == "runtime-original",
        "missing runtime setting removed the original image");
  finish(unchanged_input, {{"status", "failed"}, {"compute_status", "failed"},
                           {"gpu_count", 0}, {"elapsed_seconds", 2}},
         naim::HostAssignmentStatus::Failed);
  service.PumpWorkflows(path, (root / "artifacts").string());
  store.UpsertControllerSetting("training_workflow_image", "runtime-repaired");
  Check(call(Request("POST", "runs/" + recovery_id + "/blocks/inputs/recover",
                     {{"action", "retry_transfer"}, {"use_current_runtime", true}})).status_code == 422,
        "runtime changed without a new compute attempt");
  Check(call(Request("POST", "runs/" + recovery_id + "/blocks/inputs/recover",
                     {{"action", "new_attempt"}, {"use_current_runtime", true}})).status_code == 200,
        "failed action could not select the repaired runtime");
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto repaired_input = recovery_job();
  Check(repaired_input != failed_input && !repaired_input.empty(),
        "recovery did not retain separate attempt identities");
  Check(json::parse(store.LoadModelTrainingJob(repaired_input)->training_config_json).at("training_image") == "runtime-repaired" &&
        json::parse(store.LoadModelTrainingJob(failed_input)->training_config_json).at("training_image") == "runtime-original",
        "recovery lost original or repaired runtime provenance");
  const auto recovered = json::parse(store.LoadModelTrainingRun(recovery_id)->payload_json);
  Check(recovered.at("graph") == recovery_run.at("graph") &&
        recovered.at("training_image") == "runtime-original",
        "runtime recovery changed the fixed plan or default runtime");

  finish(repaired_input, {{"status", "failed"}, {"compute_status", "failed"},
                          {"gpu_count", 0}, {"elapsed_seconds", 2}},
         naim::HostAssignmentStatus::Failed);
  service.PumpWorkflows(path, (root / "artifacts").string());
  Check(call(Request("POST", "runs/" + recovery_id + "/blocks/inputs/recover",
                     {{"action", "new_attempt"}, {"update_pending_runtime", true}})).status_code == 422,
        "pending actions changed runtime without explicit selection");
  Check(call(Request("POST", "runs/" + recovery_id + "/blocks/inputs/recover",
                     {{"action", "new_attempt"}, {"use_current_runtime", true},
                      {"update_pending_runtime", true}})).status_code == 200,
        "failed action could not update the remaining runtime");
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto upgraded = json::parse(store.LoadModelTrainingRun(recovery_id)->payload_json);
  Check(upgraded.at("training_image") == "runtime-repaired" &&
        upgraded.at("graph") == recovery_run.at("graph") &&
        upgraded.at("runtime_revisions").back().at("previous_image") == "runtime-original" &&
        upgraded.at("runtime_revisions").back().at("block_id") == "inputs",
        "pending runtime upgrade lost its history or changed the graph");
  for (std::size_t index = 0; index < recovered.at("stages").size(); ++index)
    if (recovered.at("stages")[index].value("status", std::string{}) == "completed")
      Check(upgraded.at("stages")[index] == recovered.at("stages")[index],
            "pending runtime upgrade changed completed results");
  Check(json::parse(store.LoadModelTrainingJob(failed_input)->training_config_json).at("training_image") == "runtime-original",
        "pending runtime upgrade changed an earlier attempt");

  // Recovery changes only the future attempt and retains prior costs and work.
  const auto budget_input = recovery_job();
  finish(budget_input, prepared_report, naim::HostAssignmentStatus::Applied);
  service.PumpWorkflows(path, (root / "artifacts").string());
  std::string budget_job;
  const auto before_budget_failure = json::parse(store.LoadModelTrainingRun(recovery_id)->payload_json);
  for (const auto &stage : before_budget_failure.at("stages"))
    if (stage.at("key") == "train" && !stage.at("job_ids").empty())
      budget_job = stage.at("job_ids").back().get<std::string>();
  Check(!budget_job.empty(), "recovery budget test did not dispatch GPU work");
  finish(budget_job, {{"status", "failed"}, {"compute_status", "failed"},
                       {"gpu_count", 1}, {"elapsed_seconds", 10}},
         naim::HostAssignmentStatus::Failed);
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto original_config = store.LoadModelTrainingJob(budget_job)->training_config_json;
  Check(json::parse(original_config).at("min_free_disk_bytes") ==
            100ULL * 1024 * 1024 * 1024 &&
            !json::parse(original_config).contains("min_free_disk_gib"),
        "zero storage override did not retain the saved byte limit");
  Check(json::parse(original_config).at("workflow_limit_reason") == "gpu_budget",
        "a budget-clipped action was treated as a normal action time limit");
  const auto original_payload = store.LoadModelTrainingRun(recovery_id)->payload_json;
  const auto recover_path = "runs/" + recovery_id + "/blocks/train/recover";
  for (const auto &invalid : json::array({
         {{"action", "new_attempt"}, {"settings", {{"unknown_parameter", 1}}}},
         {{"action", "new_attempt"}, {"settings", {{"max_minutes", -1}}}},
         {{"action", "new_attempt"}, {"settings", {{"min_free_disk_gib", -1}}}},
         {{"action", "new_attempt"}, {"settings", {{"min_free_disk_gib", 1048577}}}},
         {{"action", "new_attempt"}, {"gpu_budget_hours", .001}},
         {{"action", "retry_transfer"}, {"settings", {{"max_minutes", 3}}}}})) {
    Check(call(Request("POST", recover_path, invalid)).status_code == 422,
          "invalid recovery settings or budget were accepted");
    Check(store.LoadModelTrainingRun(recovery_id)->payload_json == original_payload,
          "rejected recovery changed the run");
  }
  Check(call(Request("POST", "runs/" + recovery_id + "/blocks/model/recover",
                     {{"action", "new_attempt"}, {"gpu_budget_hours", .25}})).status_code == 409,
        "recovery changed completed source work");
  const auto adjusted_response = call(Request("POST", recover_path,
      {{"action", "new_attempt"}, {"settings", {{"max_minutes", 3}, {"min_free_disk_gib", 32.5}}},
       {"gpu_budget_hours", .25}}));
  Check(adjusted_response.status_code == 200, "failed action settings could not be adjusted");
  const auto adjusted = json::parse(adjusted_response.body).at("run");
  Check(adjusted.at("budget").at("limit_hours") == .25 &&
        adjusted.at("budget").at("used_hours").get<double>() >= 10.0 / 3600,
        "recovery reset previous compute cost or lost its new limit");
  const auto adjusted_raw = json::parse(store.LoadModelTrainingRun(recovery_id)->payload_json);
  const auto &revision = adjusted_raw.at("recovery_revisions").back();
  Check(revision.at("block_id") == "train" && revision.at("budget_before") == .02 &&
        revision.at("budget_after") == .25 && revision.at("settings_after").at("max_minutes") == 3,
        "recovery adjustment lost its audit history");
  const auto before_adjustment = json::parse(original_payload);
  for (const auto &stage : before_adjustment.at("stages"))
    if (stage.at("manual_status") == "completed")
      for (const auto &after : adjusted_raw.at("stages"))
        if (after.at("key") == stage.at("key"))
          Check(after == stage, "recovery changed a completed action");
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto shared_id = adjusted.at("experiment_budget_id").get<std::string>();
  naim::controller::TrainingBudgetLedger shared_ledger(path);
  Check(shared_ledger.Read(shared_id).at("limit_hours") == .02,
        "run recovery silently raised the shared experiment allowance");
  const auto waiting_budget =
      json::parse(call(Request("GET", "runs/" + recovery_id)).body).at("run");
  for (const auto &stage : waiting_budget.at("stages"))
    if (stage.at("key") == "train")
      Check(stage.at("status") == "awaiting_budget" &&
                stage.contains("budget_wait"),
            "insufficient shared time failed the block instead of explaining "
            "the wait");
  shared_ledger.Increase(shared_id, .25);
  service.PumpWorkflows(path, (root / "artifacts").string());
  std::string next_budget_job;
  const auto after_adjustment = json::parse(store.LoadModelTrainingRun(recovery_id)->payload_json);
  for (const auto &stage : after_adjustment.at("stages"))
    if (stage.at("key") == "train") next_budget_job = stage.at("job_ids").back();
  Check(next_budget_job != budget_job && !next_budget_job.empty(), "recovery repeated the original attempt ID");
  Check(json::parse(store.LoadModelTrainingJob(next_budget_job)->training_config_json)
                .at("min_free_disk_bytes") == 65ULL * 1024 * 1024 * 1024 / 2 &&
            store.LoadModelTrainingJob(budget_job)->training_config_json == original_config,
        "storage recovery did not apply GiB units only to the new attempt");
  const auto next_config = json::parse(store.LoadModelTrainingJob(next_budget_job)->training_config_json);
  Check(next_config.at("workflow_deadline_seconds") == 180 &&
        next_config.at("workflow_limit_reason") == "time_limit" &&
        next_config.at("gpu_budget_hours") == .25 &&
        store.LoadModelTrainingJob(budget_job)->training_config_json == original_config,
        "new recovery settings changed old compute or failed to reach the new attempt");

  // A bounded action exposes only its registered, contained saved checkpoints.
  auto checkpoint_reader = reader;
  checkpoint_reader.id = "bounded-reader";
  checkpoint_reader.status = "stopped";
  checkpoint_reader.output_root = "/compute/bounded-reader";
  store.UpsertModelTrainingJob(checkpoint_reader);
  auto checkpoint_assignment = reader_assignment;
  checkpoint_assignment.id = 0;
  checkpoint_assignment.plane_name = "training:bounded-reader";
  checkpoint_assignment.progress_json = json{{"report", {
      {"artifact_path", "/compute/bounded-reader/asr"}, {"frozen_parameters_unchanged", true},
      {"stop_reason", "time_limit"},
      {"storage_publication", {{"status", "verified"}, {"node_name", "store01"}}},
      {"checkpoints", json::array({
          {{"path", "/compute/bounded-reader/checkpoint-100"}, {"resumable", true}},
          {{"path", "/elsewhere/checkpoint-200"}, {"resumable", true}}})}}}}.dump();
  store.EnsureHostAssignment(checkpoint_assignment);
  const auto checkpoints = json::parse(call(Request("GET", "resources")).body).at("checkpoint_jobs");
  Check(checkpoints.size() == 1 && checkpoints[0].at("id") == "bounded-reader" &&
        checkpoints[0].at("checkpoints").size() == 1 &&
        checkpoints[0].at("checkpoints")[0].at("step") == 100,
        "bounded checkpoints missing or escaped checkpoint accepted");
  auto restoration = block("restore", "checkpoint");
  restoration["settings"].update({{"source_job_id", "bounded-reader"},
      {"checkpoint_step", 100}, {"node_name", "compute"}});
  auto restore_save = block("save-restored", "publish");
  restore_save["settings"].update({{"storage_node", "store01"}, {"name", "Restored reader"}});
  const json restore_graph = {{"nodes", json::array({restoration, restore_save})},
      {"edges", json::array({{{"source", "restore"}, {"target", "save-restored"}, {"targetHandle", "model"}}})}};
  const auto restore_draft = json::parse(call(Request("POST", "drafts",
      {{"output_name", "Restore checkpoint"}, {"graph", restore_graph}, {"gpu_budget_hours", .01}})).body).at("draft");
  const auto restored_run = json::parse(call(Request("POST", "drafts/" + restore_draft.at("id").get<std::string>() + "/start",
      {{"revision", restore_draft.at("revision")}})).body).at("run");
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto restored_raw = json::parse(store.LoadModelTrainingRun(restored_run.at("id"))->payload_json);
  const auto restore_job_id = restored_raw.at("stages")[0].at("job_ids").back().get<std::string>();
  const auto restore_job = *store.LoadModelTrainingJob(restore_job_id);
  const auto restore_config = json::parse(restore_job.training_config_json);
  Check(restore_job.method == "dataset_prepare" && restore_job.base_model_path == "/compute/bounded-reader/asr" &&
        restore_config.at("gpu_ids").empty() && restore_config.at("checkpoint_path") == "/compute/bounded-reader/checkpoint-100/model.safetensors",
        "checkpoint restoration did not dispatch immutable source weights without GPUs");
  finish(restore_job_id, {{"status", "completed"}, {"artifact_path", "/compute/restored/asr"},
      {"requires_calibration", true}, {"gpu_count", 0}, {"elapsed_seconds", 1},
      {"storage_publication", {{"status", "verified"}, {"node_name", "store01"}}}}, naim::HostAssignmentStatus::Applied);
  service.PumpWorkflows(path, (root / "artifacts").string());
  const auto restore_snapshot = json::parse(call(Request("GET", "runs/" + restored_run.at("id").get<std::string>() + "/snapshot")).body).at("run");
  Check(restore_snapshot.at("status") == "failed" &&
        restore_snapshot.at("stages")[1].at("error_message").get<std::string>().find("Calibrate") != std::string::npos,
        "uncalibrated restored weights were published");

  // A publication check must be complete and identify the selected graph result.
  const auto publication_case = [&](bool complete, bool matching) {
    auto source = block("source", "model"); source["settings"]["model_path"] = "/models/selected";
    auto measured = block("measured", "evaluate");
    measured["settings"].update({{"node_name", "compute"}, {"gpu_ids", {"3"}}});
    auto save = block("save", "publish"); save["settings"]["storage_node"] = "store01";
    auto data = block("data", "dataset"); data["settings"]["job_id"] = "prepared";
    const json checked_graph = {{"nodes", json::array({source, data, measured, save})}, {"edges", json::array({
        {{"source", "source"}, {"target", "measured"}, {"targetHandle", "model"}},
        {{"source", "data"}, {"target", "measured"}, {"targetHandle", "dataset"}},
        {{"source", "source"}, {"target", "save"}, {"targetHandle", "model"}},
        {{"source", "measured"}, {"target", "save"}, {"targetHandle", "check"}}})}};
    auto draft = json::parse(call(Request("POST", "drafts", {{"output_name", "Exact publication"}, {"graph", checked_graph}, {"gpu_budget_hours", 1}})).body).at("draft");
    auto started = json::parse(call(Request("POST", "drafts/" + draft.at("id").get<std::string>() + "/start", {{"revision", draft.at("revision")}})).body).at("run");
    auto record = *store.LoadModelTrainingRun(started.at("id")); auto raw = json::parse(record.payload_json);
    json model = {{"model_path", "/models/selected"}, {"storage_publication", {{"status", "verified"}, {"node_name", "store01"}}}};
    auto identity = model; identity.update({{"kind", "model"}, {"workflow_run_id", raw.at("id")}, {"workflow_stage_id", "source"}, {"workflow_output_key", "output"}});
    const auto checksum = naim::ComputeSha256Hex(identity.dump());
    for (auto &stage : raw["stages"]) if (stage.at("key") != "save") {
      stage["manual_status"] = "completed";
      stage["result"] = stage.at("key") == "source" ? model : json{{"evaluation", {{"complete", complete}}}, {"model_size_bytes", 5400000000ULL}, {"quantization", "none"}, {"evaluated_model_result_id", matching ? checksum : "other-reader"}};
    }
    record.payload_json = raw.dump(); store.UpsertModelTrainingRun(record);
    service.PumpWorkflows(path, (root / "artifacts").string());
    const auto snapshot = json::parse(call(Request("GET", "runs/" + started.at("id").get<std::string>() + "/snapshot")).body).at("run");
    return snapshot.at("stages").back();
  };
  const auto published = publication_case(true, true);
  Check(published.at("status") == "completed" && published.at("result").at("model_size_bytes") == 5400000000ULL &&
        published.at("result").at("quantization") == "none", "complete matching publication check or measured file metadata rejected");
  Check(publication_case(false, true).at("status") == "failed", "partial evaluation allowed publication");
  Check(publication_case(true, false).at("status") == "failed",
        "a different model's evaluation allowed publication");

  CheckSavedResultSelection(root, executor);
  CheckResourceSourceNames(root);

  // A lower score cannot select an ineligible model, and comparisons must use
  // dev data.
  const auto select_case = [&](double candidate_score, bool allowed, const std::string &split,
                               bool gated = false, const std::string &metric = "goal.actual") {
    auto select_graph = graph;
    auto second = graph["nodes"][0]; second["id"] = "second";
    select_graph["nodes"].push_back(second);
    select_graph["nodes"].push_back({{"id", "select"}, {"type", "select_model"},
        {"settings", {{"desired_wer_reduction_percent", 20}}}});
    select_graph["edges"] = json::array({
        {{"source", "model"}, {"target", "select"}, {"targetHandle", "baseline"}},
        {{"source", "second"}, {"target", "select"}, {"targetHandle", "candidate"}}});
    if (gated) {
      auto condition = block("quality", "condition");
      condition["settings"].update({{"metric", metric}, {"operator", "gte"}, {"target", 20}});
      auto final_test = evaluation;
      final_test["settings"]["gpu_ids"] = {"3"};
      select_graph["nodes"].push_back(dataset_block);
      select_graph["nodes"].push_back(condition);
      select_graph["nodes"].push_back(final_test);
      for (const auto &edge : json::array({
          {{"source", "select"}, {"target", "quality"}, {"targetHandle", "report"}},
          {{"source", "select"}, {"target", "evaluation"}, {"targetHandle", "model"}},
          {{"source", "data"}, {"target", "evaluation"}, {"targetHandle", "dataset"}},
          {{"source", "quality"}, {"target", "evaluation"}, {"targetHandle", "after"}}}))
        select_graph["edges"].push_back(edge);
      Check(naim::controller::ValidateTrainingWorkflow(select_graph).at("ok"),
            "a measured model could not supply a quality condition");
      auto wrong_type = select_graph;
      wrong_type["edges"][2]["source"] = "data";
      Check(!naim::controller::ValidateTrainingWorkflow(wrong_type).at("ok").get<bool>(),
            "a dataset was accepted as a measured model or report");
    }
    auto created = json::parse(call(Request("POST", "drafts", {{"output_name", "Selection check"},
        {"graph", select_graph}, {"gpu_budget_hours", 1}})).body).at("draft");
    auto started = json::parse(call(Request("POST", "drafts/" + created.at("id").get<std::string>() +
        "/start", {{"revision", created.at("revision")}})).body).at("run");
    auto record = *store.LoadModelTrainingRun(started.at("id"));
    auto raw = json::parse(record.payload_json);
    for (auto &stage : raw["stages"]) if (stage.at("key") == "model" || stage.at("key") == "second") {
      const bool candidate = stage.at("key") == "second";
      stage["manual_status"] = "completed";
      stage["result"] = {{"model_path", candidate ? "/candidate" : "/baseline"}, {"node_name", "compute"},
          {"dataset_manifest_sha256", "same-version"}, {"split", candidate ? split : "validation"},
          {"evaluation", {{"hard_wer", candidate ? candidate_score : .2}}},
          {"calibration", {{"eligible", candidate ? allowed : true}}}};
    }
    if (gated)
      for (auto &stage : raw["stages"]) if (stage.at("key") == "data") {
        for (const auto &prepared : completed_run.at("stages"))
          if (prepared.at("key") == "inputs") stage["result"] = prepared.at("result");
        stage["manual_status"] = "completed";
      }
    record.payload_json = raw.dump(); store.UpsertModelTrainingRun(record);
    service.PumpWorkflows(path, (root / "artifacts").string());
    return json::parse(call(Request("GET", "runs/" + started.at("id").get<std::string>() + "/snapshot")).body).at("run");
  };
  for (const auto &test : {std::pair<double, bool>{.1, false}, {.2, true}}) {
    const auto selected = select_case(test.first, test.second, "validation");
    for (const auto &stage : selected.at("stages")) if (stage.at("key") == "select")
      Check(stage.at("result").at("model_path") == "/baseline" &&
            !stage.at("result").at("goal").at("passed").get<bool>(),
            "ineligible reader or tie replaced baseline or claimed a gain");
  }
  const auto improved = select_case(.1, true, "validation");
  for (const auto &stage : improved.at("stages")) if (stage.at("key") == "select")
    Check(stage.at("result").at("model_path") == "/candidate" &&
          stage.at("result").at("selection").at("relative_improvement") == .5 &&
          stage.at("result").at("goal").at("passed").get<bool>(),
          "eligible development gain not selected");
  const auto held_out = select_case(.1, true, "test");
  Check(held_out.at("status") == "failed", "held-out test was used for model selection");
  const auto below_goal = select_case(.17, true, "validation", true);
  for (const auto &stage : below_goal.at("stages"))
    if (stage.at("key") == "evaluation")
      Check(stage.at("status") == "skipped" && stage.at("job_ids").empty(),
            "a missed model quality goal allocated final test work");
  Check(below_goal.at("budget").at("used_hours") == 0 &&
        below_goal.at("budget").at("reserved_hours") == 0,
        "a skipped final test consumed or reserved GPU time");
  const auto above_goal = select_case(.1, true, "validation", true);
  for (const auto &stage : above_goal.at("stages"))
    if (stage.at("key") == "evaluation")
      Check(!stage.at("job_ids").empty() && stage.at("status") != "skipped",
            "a passed model quality goal did not permit final testing");
  const auto missing_metric = select_case(.1, true, "validation", true, "evaluation.missing");
  Check(missing_metric.at("status") == "failed", "a missing quality value allowed continuation");
  for (const auto &stage : missing_metric.at("stages"))
    if (stage.at("key") == "quality")
      Check(stage.at("error_message").get<std::string>().find("evaluation.missing") != std::string::npos,
            "the quality error did not identify its missing metric");

  // Training runtime work must not reopen or migrate the unrelated skills
  // store.
  const auto isolated_path = (root / "isolated.sqlite").string();
  naim::ControllerStore isolated(isolated_path);
  isolated.Initialize();
  const std::filesystem::path skills_path = isolated_path + ".skills.rocksdb";
  const std::filesystem::path saved_skills = isolated_path + ".skills-paused";
  std::filesystem::rename(skills_path, saved_skills);
  {
    std::ofstream marker(skills_path);
    marker << "temporarily unavailable";
  }
  auto isolated_catalogue = client.Send(
      isolated_path, (root / "artifacts").string(), Request("GET", "blocks"));
  Check(isolated_catalogue && isolated_catalogue->status_code == 200,
        "training catalogue depended on the skills store");
  service.PumpWorkflows(isolated_path, (root / "artifacts").string());
  const auto missing_job =
      client.Send(isolated_path, (root / "artifacts").string(),
                            Request("GET", "jobs/missing"));
  Check(missing_job && missing_job->status_code == 404,
        "training progress depended on the skills store");
  std::filesystem::remove(skills_path);
  std::filesystem::rename(saved_skills, skills_path);

  // Long progress reads return current work without replaying every old page.
  naim::controller::TrainingProgressStore progress(root / "progress.rocksdb");
  progress.Open();
  for (int i = 0; i < 12000; ++i)
    progress.Append("metric", {{"step", i}, {"loss", 1.0 / (i + 1)}});
  const auto tail = progress.Tail("metric", 10);
  const auto sample = progress.Sample("metric", 100);
  Check(tail.size() == 10 && tail.back().payload.at("step") == 11999,
        "latest progress is stale");
  Check(sample.front().payload.at("step") == 0 &&
            sample.back().payload.at("step") == 11999 && sample.size() <= 100,
        "full history sampling lost endpoints");
  const std::string runtime_image =
      "example.invalid/training@sha256:" + std::string(64, 'b');
  Check(call(Request("PUT", "runtime",
                     {{"image", "example.invalid/training:latest"}}))
            .status_code == 422,
        "mutable native runtime accepted");
  Check(
      call(Request("PUT", "runtime", {{"image", runtime_image}})).status_code ==
              200 &&
          json::parse(call(Request("GET", "runtime")).body).at("image") ==
              runtime_image,
      "native runtime could not be managed through its API");
  // A graph block named cleanup must not be routed as a run cleanup API.
  const json cleanup_recovery{
      {"id", "cleanup-recovery"}, {"control", "stopped"},
      {"graph", {{"nodes", json::array({{{"id", "cleanup"},
                                          {"type", "cleanup_artifacts"}}})}}},
      {"stages", json::array({{{"key", "cleanup"}, {"label", "Cleanup"},
                                 {"manual_status", "failed"},
                                 {"job_ids", json::array()}}})}};
  store.UpsertModelTrainingRun({"cleanup-recovery", cleanup_recovery.dump()});
  const auto cleanup_retry = call(Request(
      "POST", "runs/cleanup-recovery/blocks/cleanup/recover",
      {{"action", "new_attempt"}}));
  Check(cleanup_retry.status_code == 200 &&
            json::parse(cleanup_retry.body).at("run").at("stages")[0]
                .at("recovery_pending") == true,
        "block cleanup collided with the run cleanup route");
  return 0;
}
