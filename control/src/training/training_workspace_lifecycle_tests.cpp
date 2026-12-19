#include "naim/control/training/training_artifacts.h"
#include "default_settings.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_storage_lifecycle.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <sstream>
#include <stdexcept>

int training_workspace_lifecycle_tests() {
  using Json = nlohmann::json;
  using naim::controller::TrainingArtifacts;
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("naim-workspace-lifecycle-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(directory);
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  const auto rejects = [&](auto function, const char *message) {
    bool failed = false;
    try {
      function();
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed, message);
  };
  try {
    naim::ControllerStore store((directory / "controller.sqlite").string());
    store.Initialize();
    Json pins_fixture = {
        {"control", "running"},
        {"graph",
         {{"nodes", {{{"id", "recover"}, {"path", "/checked/input"}}}}}},
        {"stages",
         {{{"key", "recover"},
           {"manual_status", "pending"},
           {"recovery_input", {{"job_id", "pinned-job"}}},
           {"result", std::string(100000, 'x')}}}}};
    store.UpsertModelTrainingRun({"pins-fixture", pins_fixture.dump()});
    const auto pin_records = store.LoadPendingTrainingStoragePins();
    check(pin_records.size() == 1, "Pending storage pins were lost.");
    const auto projected_pins = Json::parse(pin_records.front().payload_json);
    check(projected_pins.at("graph") == pins_fixture.at("graph") &&
              projected_pins.at("stages")[0].at("recovery_input") ==
                  pins_fixture.at("stages")[0].at("recovery_input") &&
              !projected_pins.at("stages")[0].contains("result"),
          "Storage projection must preserve typed pins and omit results.");
    pins_fixture["workflow_finished"] = true;
    store.UpsertModelTrainingRun({"pins-fixture", pins_fixture.dump()});
    check(store.LoadPendingTrainingStoragePins().empty(),
          "Finished workflows must not pin local working copies.");
    pins_fixture["hidden"] = true;
    store.UpsertModelTrainingRun({"pins-fixture", pins_fixture.dump()});
    naim::RegisteredHostRecord storage;
    storage.node_name = "store01";
    storage.registration_state = "registered";
    storage.storage_role_enabled = true;
    storage.capabilities_json = R"({"storage_root":"/storage"})";
    store.UpsertRegisteredHost(storage);
    auto compute = storage;
    compute.node_name = "compute";
    compute.storage_role_enabled = false;
    compute.capabilities_json =
        R"({"storage_root":"/compute","runtime_capabilities":{"training_workspace_release":1}})";
    store.UpsertRegisteredHost(compute);
    Json manifest = {
        {"schema_version", 1},
        {"id", "workspace-fixture"},
        {"version", "1"},
        {"label", "Workspace fixture"},
        {"description", "File lifecycle protocol fixture."},
        {"image", "example.invalid/runtime@sha256:" + std::string(64, 'a')},
        {"families", Json::array({"fixture"})},
        {"operations",
         Json::array(
             {{{"id", "train"},
               {"label", "Fixture output"},
               {"description", "No model execution in this fixture."},
               {"entrypoint", Json::array({"python3", "-m", "fixture"})},
               {"inputs", Json::array()},
               {"outputs",
                Json::array({{{"key", "model"},
                              {"type", "model"},
                              {"label", "Model"},
                              {"description", "Checked fixture bytes."}}})},
               {"parameters",
                {{"type", "object"},
                 {"properties", Json::object()},
                 {"additionalProperties", false}}},
               {"resources",
                {{"gpu", false},
                 {"min_gpu_memory_mb", 0},
                 {"min_host_memory_mb", 1},
                 {"min_disk_mb", 1}}}}})}};
    naim::controller::ValidateTrainingExecutor(manifest);
    naim::ModelTrainingJobRecord job;
    job.id = "model-job";
    job.status = "completed";
    job.node_name = "compute";
    job.output_name = "Saved fixture";
    job.output_root = "/compute/training/workflows/source-run/model-job";
    job.training_config_json =
        Json{{"executor_manifest", manifest},
             {"storage_publication",
              {{"format", "files-v2"}, {"node_name", "store01"}}}}
            .dump();
    store.UpsertModelTrainingJob(job);
    const std::string sha(64, '1'), manifest_sha(64, '2');
    const Json publication = {
        {"type", "files-v2"},
        {"status", "verified"},
        {"node_name", "store01"},
        {"payload_kind", "directory"},
        {"payload_relative_path", "training/artifacts/v2/" + sha + "/payload"},
        {"manifest_relative_path",
         "training/artifacts/manifests/" + manifest_sha + ".json"},
        {"manifest_sha256", manifest_sha},
        {"size_bytes", 4},
        {"file_count", 1}};
    const Json model = {
        {"artifact_contract_version", 2},
        {"sha256", sha},
        {"kind", "model"},
        {"format", "fixture-v2"},
        {"dependencies", Json::array()},
        {"size_bytes", 4},
        {"file_count", 1},
        {"path_kind", "directory"},
        {"path", job.output_root + "/model"},
        {"manifest_path", job.output_root + "/manifests/model.json"},
        {"manifest_relative_path", "manifests/model.json"},
        {"manifest_sha256", manifest_sha},
        {"storage_publication", publication}};
    naim::HostAssignment original;
    original.node_name = "compute";
    original.plane_name = "training:" + job.id;
    original.assignment_type = "model-training-run";
    original.desired_state_json = Json{{"job_id", job.id}}.dump();
    int original_id = store.EnsureHostAssignment(original);
    store.UpdateHostAssignmentStatus(original_id,
                                     naim::HostAssignmentStatus::Claimed);
    Json report = {{"job_id", job.id},
                   {"assignment_id", original_id},
                   {"status", "completed"},
                   {"outputs", {{"model", model}}},
                   {"storage_publication",
                    {{"type", "files-v2"},
                     {"status", "verified"},
                     {"node_name", "store01"},
                     {"report_relative_path",
                      "training/workflows/source-run/model-job/report.json"},
                     {"report_sha256", std::string(64, '3')}}}};
    store.UpdateHostAssignmentProgress(original_id,
                                       Json{{"report", report}}.dump());
    store.UpdateHostAssignmentStatus(original_id,
                                     naim::HostAssignmentStatus::Applied);
    TrainingArtifacts artifacts(store);
    artifacts.RegisterJob(job.id, job.output_name);
    check(artifacts.Resolve(sha, "store01", true).at("copy_role") ==
              "canonical",
          "verified publication was not available as an independent storage "
          "copy");
    Json prepared_inputs = {{"artifact", artifacts.Resolve(sha, "store01", true)}};
    Json prepared_configuration = Json::object();
    naim::controller::PrepareTrainingExecutorInputs(store, "store01", "/storage/next-job",
        prepared_inputs, prepared_configuration, false, &artifacts);
    check(!prepared_inputs.at("artifact").contains("copy_role"),
          "the internal copy role entered an executor content manifest");
    {
      const auto original = compute.capabilities_json;
      auto capabilities = Json::parse(original);
      capabilities["runtime_capabilities"]["training_input_cache"] = 2;
      compute.capabilities_json = capabilities.dump();
      store.UpsertRegisteredHost(compute);
      Json shared = {{"model", artifacts.Resolve(sha, "compute", true)}};
      const auto existing_path = shared.at("model").at("path");
      Json configuration;
      naim::controller::PrepareTrainingExecutorInputs(
          store, "compute", "/compute/next-action", shared, configuration, true,
          &artifacts);
      check(shared.at("model").at("path") == existing_path &&
                !shared.at("model").contains("transfer") &&
                configuration.at("executor_files").empty(),
            "a checked local copy was rebuilt for the next action");
      const auto trims = [&] {
        return store.LoadHostAssignments("compute", std::nullopt,
                                         "training-cache-trim:compute");
      };
      const auto queue = [&](std::uint64_t reclaimable) {
        naim::controller::QueueTrainingCacheTrim(
            store, "compute", 100, Json::array(),
            {{"complete", true}, {"reclaimable_bytes", reclaimable}}, {});
      };
      const auto finish = [&](std::uint64_t removed, int age_seconds) {
        const auto latest = trims().back();
        const auto plan = Json::parse(latest.desired_state_json).at("plan");
        store.UpdateHostAssignmentStatus(latest.id,
                                         naim::HostAssignmentStatus::Claimed);
        store.UpdateHostAssignmentProgress(
            latest.id, Json{{"cache_trim",
                             {{"trim_key", plan.at("trim_key")},
                              {"removed_files", removed}}}}
                           .dump());
        store.UpdateHostAssignmentStatus(latest.id,
                                         naim::HostAssignmentStatus::Applied);
        const std::time_t queued = std::time(nullptr) - age_seconds;
        std::ostringstream stamp;
        stamp << std::put_time(std::gmtime(&queued), "%Y-%m-%d %H:%M:%S");
        store.UpsertControllerSetting("training.storage.trim-last.compute",
                                      stamp.str());
      };
      queue(0);
      check(trims().empty(), "a fully pinned cache queued a trim");
      queue(8);
      check(trims().size() == 1, "removable cache files did not queue a trim");
      finish(0, 60);
      queue(8);
      check(trims().size() == 1, "a trim with no effect repeated each minute");
      queue(16);
      check(trims().size() == 2,
            "new reclaimable files waited for the earlier trim");
      finish(1, 60);
      queue(16);
      check(trims().size() == 3, "an effective trim could not continue");
      finish(0, 16 * 60);
      queue(16);
      check(trims().size() == 4, "a trim with no effect never ran again");
      finish(0, 60);
      naim::controller::QueueTrainingCacheTrim(store, "compute", 200,
                                               Json::array(), Json(), {});
      check(trims().size() == 5,
            "missing cache telemetry or a new target blocked a trim");
      store.UpdateHostAssignmentStatus(trims().back().id,
                                       naim::HostAssignmentStatus::Superseded);
      compute.capabilities_json = original;
      store.UpsertRegisteredHost(compute);
    }
    sqlite3 *raw = nullptr;
    check(sqlite3_open(store.db_path().c_str(), &raw) == SQLITE_OK,
          "lease fixture database unavailable");
    const int leased = sqlite3_exec(
        raw,
        "CREATE TABLE training_execution_lease(id INTEGER PRIMARY KEY,owner "
        "TEXT,expires INTEGER);"
        "INSERT INTO training_execution_lease "
        "VALUES(1,'lease',CAST(strftime('%s','now') AS INTEGER)+60)",
        nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    check(leased == SQLITE_OK, "lease fixture could not be recorded");
    rejects([&] { artifacts.RetireWorkspace(job.id, "another-lease"); },
            "workspace retirement bypassed its workflow execution lease");
    naim::ModelTrainingJobRecord consumer;
    consumer.id = "consumer";
    consumer.node_name = "compute";
    consumer.status = "queued";
    consumer.base_model_path = job.output_root + "/model";
    consumer.output_root = "/compute/training/workflows/other-run/consumer";
    artifacts.CommitJob(consumer);
    rejects([&] { artifacts.RetireWorkspace(job.id, "lease"); },
            "a queued consumer lost its input copy");
    consumer.status = "completed";
    store.UpsertModelTrainingJob(consumer);
    const auto record_report = [&](bool wrong_assignment = false) {
      // Terminal worker receipts are immutable. Each fixture outcome needs a
      // new assignment instead of rewriting an applied receipt.
      ++original.desired_generation;
      const int previous = original_id;
      original_id = store.EnsureHostAssignment(original);
      check(original_id > previous, "fixture did not create a new assignment");
      report["assignment_id"] = original_id + (wrong_assignment ? 1 : 0);
      store.UpdateHostAssignmentStatus(original_id,
                                       naim::HostAssignmentStatus::Claimed);
      store.UpdateHostAssignmentProgress(original_id,
                                         Json{{"report", report}}.dump());
      store.UpdateHostAssignmentStatus(original_id,
                                       naim::HostAssignmentStatus::Applied);
    };
    job.status = "stopped";
    store.UpsertModelTrainingJob(job);
    report["status"] = "stopped";
    report["stop_reason"] = "user";
    record_report();
    check(!artifacts.CanRetireWorkspace(job.id),
          "a manual stop was treated as completed training");
    rejects([&] { artifacts.RetireWorkspace(job.id, "lease"); },
            "manual stop lost its recovery workspace");
    report["stop_reason"] = "time_limit";
    report["storage_publication"]["status"] = "pending";
    record_report();
    check(!artifacts.CanRetireWorkspace(job.id),
          "time-limited work without durable publication was eligible");
    report["storage_publication"]["status"] = "verified";
    record_report(true);
    check(!artifacts.CanRetireWorkspace(job.id),
          "a receipt for another assignment made stopped work eligible");
    record_report();
    check(artifacts.CanRetireWorkspace(job.id),
          "published time-limited training could not release its workspace");
    artifacts.RegisterJob(job.id, job.output_name);
    const auto copies_before_release = artifacts.List().at(0).at("replicas");
    const auto source_copies = std::count_if(
        copies_before_release.begin(), copies_before_release.end(),
        [](const Json &copy) { return copy.at("node_name") == "compute"; });
    const auto plan = artifacts.RetireWorkspace(job.id, "lease");
    check(artifacts.RetireWorkspace(job.id, "lease") == plan,
          "repeated retirement changed its source plan");
    rejects([&] { artifacts.Resolve(sha, "compute", true); },
            "a retiring local copy remained eligible for CUDA admission");
    check(artifacts.Resolve(sha, "compute", false).at("node_name") ==
              "store01",
          "retirement lost its canonical storage location");
    {
      const auto original_capabilities = compute.capabilities_json;
      auto capabilities = Json::parse(compute.capabilities_json);
      capabilities["runtime_capabilities"]["training_input_cache"] = 1;
      compute.capabilities_json = capabilities.dump();
      store.UpsertRegisteredHost(compute);
      Json restored_inputs = {{"model", model}}, restored_config;
      naim::controller::PrepareTrainingExecutorInputs(
          store, "compute",
          "/compute/training/workflows/future-run/future-check",
          restored_inputs, restored_config, true);
      check(restored_inputs.at("model").at("sha256") == sha &&
                restored_inputs.at("model").at("transfer").at("type") ==
                    "files-v2" &&
                restored_config.at("executor_files")[0].at(
                    "storage_node_name") == "store01",
            "a later CUDA action could not prepare the same checked version "
            "after workspace retirement");
      compute.capabilities_json = original_capabilities;
      store.UpsertRegisteredHost(compute);
    }
    consumer.id = "late-consumer";
    consumer.status = "queued";
    rejects([&] { artifacts.CommitJob(consumer); },
            "a late job raced retirement and used the old workspace path");
    check(!store.LoadModelTrainingJob(consumer.id),
          "rejected admission left a runnable job record");
    const Json receipt = {
        {"job_id", job.id},
        {"release_key", plan.at("release_key")},
        {"released", true},
        {"records_publication",
         {{"status", "verified"},
          {"node_name", "store01"},
          {"manifest_sha256", std::string(64, '4')},
          {"manifest_relative_path",
           plan.at("records_relative_root").get<std::string>() +
               "/workspace-records.json"}}}};
    rejects(
        [&] {
          artifacts.ConfirmWorkspaceRelease(job.id, receipt, original_id);
        },
        "an unrelated completed assignment confirmed workspace deletion");
    naim::HostAssignment release;
    release.node_name = "compute";
    release.plane_name = "training-release:maintenance:model-job";
    release.assignment_type = "model-training-workspace-release";
    release.desired_state_json =
        Json{{"plan", plan}, {"owner_run_id", "maintenance"}}.dump();
    const int release_id = store.EnsureHostAssignment(release);
    store.UpdateHostAssignmentStatus(release_id,
                                     naim::HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(
        release_id, Json{{"workspace_release", receipt}}.dump());
    rejects(
        [&] { artifacts.ConfirmWorkspaceRelease(job.id, receipt, release_id); },
        "an unfinished worker release was accepted");
    store.UpdateHostAssignmentStatus(release_id,
                                     naim::HostAssignmentStatus::Applied);
    artifacts.ConfirmWorkspaceRelease(job.id, receipt, release_id);
    artifacts.ConfirmWorkspaceRelease(job.id, receipt, release_id);
    artifacts.RegisterJob(job.id, job.output_name);
    rejects([&] { artifacts.Resolve(sha, "compute", true); },
            "a history refresh made the released workspace available again");
    const auto copies = artifacts.List().at(0).at("replicas");
    check(
        copies.size() == copies_before_release.size() &&
            std::count_if(copies.begin(), copies.end(),
                          [](const Json &copy) {
                            return copy.at("node_name") == "compute" &&
                                   copy.at("state") == "released";
                          }) == source_copies &&
            std::all_of(copies.begin(), copies.end(),
                        [](const Json &copy) {
                          return copy.at("node_name") == "compute" ||
                                 (copy.at("node_name") == "store01" &&
                                  copy.at("state") == "ready");
                        }),
        "release removed the immutable version or changed its canonical copy");
    report["stop_reason"] = "user";
    record_report();
    rejects([&] { artifacts.RetireWorkspace(job.id, "lease"); },
            "an unfinished attempt was released");

    // A reused stage borrows another run's output. It does not transfer the
    // source workspace lifecycle to this run, even if its job is unavailable.
    naim::ModelTrainingRunRecord maintenance;
    maintenance.id = "borrowed-output-maintenance";
    const Json cleanup = {
        {"id", "release"},
        {"type", "release_workspaces"},
        {"settings",
         {{"enabled", true},
          {"options", {{"source_run", ""}}}}}};
    maintenance.payload_json =
        Json{{"id", maintenance.id},
             {"control", "running"},
             {"budget", {{"limit_hours", 0}}},
             {"graph",
              {{"nodes", Json::array({{{"id", "borrowed"},
                                       {"type", "artifact"},
                                       {"settings", Json::object()}},
                                      cleanup})},
               {"edges", Json::array({{{"source", "borrowed"},
                                       {"sourceHandle", "output"},
                                       {"target", "release"},
                                       {"targetHandle", "after"}}})}}},
             {"stages",
              Json::array(
                  {{{"key", "borrowed"},
                    {"label", "Borrowed output"},
                    {"reused", true},
                    {"manual_status", "completed"},
                    {"job_ids", Json::array({"unavailable-borrowed-job"})}},
                   {{"key", "release"},
                    {"label", "Release owned workspaces"},
                    {"manual_status", "pending"},
                    {"job_ids", Json::array()}}})}}
            .dump();
    store.UpsertModelTrainingRun(maintenance);
    // The previous direct lifecycle checks used a test execution lease.
    check(sqlite3_open(store.db_path().c_str(), &raw) == SQLITE_OK,
          "workflow lease fixture unavailable");
    const int expired =
        sqlite3_exec(raw, "UPDATE training_execution_lease SET expires=0",
                     nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    check(expired == SQLITE_OK, "workflow lease fixture could not expire");
    naim::controller::ControllerRequestSupport support;
    naim::controller::TrainingService service(support, {});
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex("workspace-lifecycle-tests");
    session.user_id = store.CreateBootstrapAdmin("admin").id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
    naim::controller::AuthCredentials resources_caller;
    resources_caller.session_cookie_token = "workspace-lifecycle-tests";
    service.PumpWorkflows(store.db_path(), directory.string());
    const auto saved =
        Json::parse(store.LoadModelTrainingRun(maintenance.id)->payload_json);
    check(saved.at("stages").at(1).at("manual_status") == "completed" &&
              saved.at("stages").at(1).at("result").at("released_workspaces") ==
                  0,
          "workspace cleanup tried to own a reused stage's source job");

    // Losing the controller during a file check must allow the same checked
    // plan to resume through normal assignment claiming, without a new run.
    report["stop_reason"] = "time_limit";
    record_report();
    maintenance.id = "release-after-controller-outage";
    auto retry_run = Json::parse(maintenance.payload_json);
    retry_run["id"] = maintenance.id;
    retry_run["stages"][0]["reused"] = false;
    retry_run["stages"][0]["job_ids"] = Json::array({job.id});
    maintenance.payload_json = retry_run.dump();
    store.UpsertModelTrainingRun(maintenance);
    service.PumpWorkflows(store.db_path(), directory.string());
    const auto claimed_release = store.ClaimNextHostAssignment("compute");
    check(claimed_release && claimed_release->assignment_type ==
                                 "model-training-workspace-release",
          "the maintenance graph did not dispatch its release plan");
    check(sqlite3_open(store.db_path().c_str(), &raw) == SQLITE_OK,
          "release retry fixture unavailable");
    const auto expire_claim =
        "UPDATE host_assignments SET updated_at=datetime('now','-120 seconds') "
        "WHERE id=" +
        std::to_string(claimed_release->id);
    const int claim_expired =
        sqlite3_exec(raw, expire_claim.c_str(), nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    check(claim_expired == SQLITE_OK, "release claim could not expire");
    const auto retry = store.ClaimNextHostAssignment("compute");
    check(retry && retry->id == claimed_release->id &&
              retry->attempt_count == claimed_release->attempt_count + 1 &&
              retry->desired_state_json ==
                  claimed_release->desired_state_json &&
              retry->status == naim::HostAssignmentStatus::Claimed,
          "a transient outage failed release or changed its checked plan");

    // A failed or stopped run can still own completed input preparations.
    // Keep failed attempts while releasing only the already checked producer.
    auto unfinished = job;
    unfinished.id = "unfinished-job";
    unfinished.output_root =
        "/compute/training/workflows/source-run/unfinished-job";
    auto source_run = retry_run;
    source_run["id"] = "source-run";
    source_run["output_name"] = "Finished source with retained attempts";
    source_run["executors"] = Json::array({manifest});
    source_run["graph"]["nodes"][0]["type"] = "runtime.workspace-fixture.train";
    source_run["graph"]["nodes"][1]["type"] = "runtime.workspace-fixture.train";
    for (auto &node : source_run["graph"]["nodes"])
      node["settings"] = {{"node_name", "compute"},
                          {"parameters", Json::object()}};
    source_run["graph"]["edges"][0]["sourceHandle"] = "model";
    source_run["stages"][0]["confirmed"] = true;
    source_run["stages"][1]["job_ids"] = Json::array({unfinished.id});
    source_run["stages"][1]["manual_status"] = "pending";
    for (const std::string state : {"failed", "stopped", "running"}) {
      unfinished.status = state;
      store.UpsertModelTrainingJob(unfinished);
      source_run["control"] = state == "failed" ? "running" : "stopped";
      source_run["workflow_finished"] = state != "running";
      source_run["stages"][1]["manual_status"] = state;
      store.UpsertModelTrainingRun({"source-run", source_run.dump()});
      const auto resources_response =
          service.ListResources(resources_caller, store.db_path());
      check(resources_response.outcome ==
                naim::controller::ServiceOutcome::Ok,
            "finished workspace sources were unavailable");
      const auto resources = resources_response.payload;
      const auto &sources = resources.at("completed_runs");
      check(std::any_of(sources.begin(), sources.end(),
                        [](const Json &item) {
                          return item.at("id") == "source-run";
                        }) == (state != "running"),
            "workspace sources included active work or excluded finished work");
      auto terminal_cleanup = cleanup;
      terminal_cleanup["settings"]["options"]["source_run"] = "source-run";
      const auto terminal_id = "release-terminal-" + state;
      Json terminal_run = {
          {"id", terminal_id},
          {"control", "running"},
          {"budget", {{"limit_hours", 0}}},
          {"graph",
           {{"nodes", Json::array({terminal_cleanup})},
            {"edges", Json::array()}}},
          {"stages", Json::array({{{"key", "release"},
                                   {"label", "Release checked copies"},
                                   {"manual_status", "pending"},
                                   {"job_ids", Json::array()}}})}};
      store.UpsertModelTrainingRun({terminal_id, terminal_run.dump()});
      service.PumpWorkflows(store.db_path(), directory.string());
      const auto outcome =
          Json::parse(store.LoadModelTrainingRun(terminal_id)->payload_json)
              .at("stages")
              .at(0);
      if (state == "running") {
        check(outcome.at("manual_status") == "failed" &&
                  outcome.at("error_message")
                          .get<std::string>()
                          .find("no active actions") != std::string::npos,
              "an active source run entered workspace release");
      } else {
        if (!outcome.contains("retained_workspaces"))
          throw std::runtime_error("Finished source " + state + ": " +
                                   outcome.dump());
        check(outcome.at("workspace_releases").size() == 1 &&
                  outcome.at("workspace_releases")[0].at("job_id") == job.id &&
                  outcome.at("retained_workspaces").size() == 1 &&
                  outcome.at("retained_workspaces")[0].at("job_id") ==
                      unfinished.id,
              "finished-run cleanup lost an unfinished attempt or retained "
              "checked work");
      }
    }
    // Local cleanup is owner-bound and idempotent. Unresolved graph consumers
    // pin their producer even when that producer has already completed.
    {
      naim::controller::TrainingStorageLifecycle lifecycle(
          store, naim::test::kDefaultSettings.control.training);
      auto pending_source = source_run;
      pending_source["control"] = "running";
      pending_source["workflow_finished"] = false;
      pending_source["graph"]["edges"][0]["targetHandle"] = "model";
      pending_source["stages"][1]["manual_status"] = "pending";
      pending_source["stages"][1]["job_ids"] = Json::array();
      pending_source["stages"][0]["job_ids"] = Json::array({unfinished.id});
      unfinished.status = "completed";
      store.UpsertModelTrainingJob(unfinished);
      const auto preview = lifecycle.Preview(pending_source, 3, "");
      check(preview.at("items").empty() &&
                std::any_of(preview.at("retained").begin(),
                            preview.at("retained").end(),
                            [&](const Json &item) {
                              return item.at("job_id") == unfinished.id &&
                                     item.at("reason") ==
                                         "A graph consumer has not finished.";
                            }),
            "an unresolved graph consumer did not pin its producer");
      check(lifecycle.Preview(pending_source, 3, "").at("id") ==
                preview.at("id"),
            "unchanged local cleanup preview was not idempotent");
      rejects([&] { lifecycle.Status("source-run", preview.at("id"), 4, ""); },
              "another owner read the local cleanup plan");
      rejects(
          [&] {
            lifecycle.Execute("source-run", preview.at("id"), 3, "other-key");
          },
          "another key executed the local cleanup plan");
      {
        auto prepared = job;
        prepared.id = "prepared-input-lifetime";
        prepared.status = "completed";
        prepared.output_root =
            "/compute/training/workflows/source-run/" + prepared.id;
        store.UpsertModelTrainingJob(prepared);
        auto prepared_assignment = original;
        prepared_assignment.plane_name = "training:" + prepared.id;
        prepared_assignment.desired_state_json =
            Json{{"job_id", prepared.id}}.dump();
        const auto prepared_id =
            store.EnsureHostAssignment(prepared_assignment);
        auto prepared_report = report;
        prepared_report["job_id"] = prepared.id;
        prepared_report["assignment_id"] = prepared_id;
        prepared_report["status"] = "completed";
        prepared_report.erase("stop_reason");
        prepared_report["outputs"]["model"]["path"] =
            prepared.output_root + "/model";
        prepared_report["outputs"]["model"]["manifest_path"] =
            prepared.output_root + "/manifests/model.json";
        prepared_report["storage_publication"]["report_relative_path"] =
            "training/workflows/source-run/" + prepared.id + "/report.json";
        store.UpdateHostAssignmentStatus(prepared_id,
                                         naim::HostAssignmentStatus::Claimed);
        store.UpdateHostAssignmentProgress(
            prepared_id, Json{{"report", prepared_report}}.dump());
        store.UpdateHostAssignmentStatus(prepared_id,
                                         naim::HostAssignmentStatus::Applied);
        artifacts.RegisterJob(prepared.id, prepared.output_name);
        auto shared = pending_source;
        shared["stages"][0]["job_ids"] = Json::array({prepared.id});
        shared["graph"]["edges"][0]["targetHandle"] = "after";
        const auto pins_producer = [&](const Json &plan) {
          return std::any_of(plan.at("retained").begin(),
                             plan.at("retained").end(), [&](const Json &item) {
                               return item.at("job_id") == prepared.id &&
                                      item.at("reason") ==
                                          "A graph consumer has not finished.";
                             });
        };
        const auto ordinary = lifecycle.Preview(shared, 3, "");
        const auto can_release = [&](const Json &plan) {
          return std::any_of(plan.at("items").begin(), plan.at("items").end(),
                             [&](const Json &item) {
                               return item.at("job_id") == prepared.id;
                             });
        };
        check(!pins_producer(ordinary) && can_release(ordinary),
              "an ordinary sequencing report pinned its workspace");
        auto configuration = Json::parse(prepared.training_config_json);
        configuration["executor_owned_inputs"] = true;
        prepared.training_config_json = configuration.dump();
        store.UpsertModelTrainingJob(prepared);
        check(pins_producer(lifecycle.Preview(shared, 3, "")),
              "a pending After consumer lost its prepared input copies");
        auto later = shared.at("stages").at(1);
        later["key"] = "later-check";
        shared["stages"].push_back(later);
        auto later_node = shared.at("graph").at("nodes").at(1);
        later_node["id"] = "later-check";
        shared["graph"]["nodes"].push_back(later_node);
        shared["graph"]["edges"].push_back(
            {{"id", "later-check-input"},
             {"source", shared["stages"][1]["key"]},
             {"sourceHandle", "model"},
             {"target", "later-check"},
             {"targetHandle", "model"}});
        shared["stages"][1]["manual_status"] = "completed";
        check(pins_producer(lifecycle.Preview(shared, 3, "")),
              "a later dependent check lost its prepared input copies");
        shared["stages"][2]["manual_status"] = "completed";
        const auto finished = lifecycle.Preview(shared, 3, "");
        check(!pins_producer(finished) && can_release(finished),
              "completed consumers kept the prepared workspace pinned");
      }
      std::set<std::string> present{"cached"};
      check(
          naim::controller::TrainingStorageReservation(
              {{"min_free_disk_bytes", 20},
               {"storage_missing_inputs", {{"cached", 100}, {"shared", 200}}}},
              present) == 220 &&
              naim::controller::TrainingStorageReservation(
                  {{"min_free_disk_bytes", 5},
                   {"storage_missing_inputs", {{"shared", 200}}}},
                  present) == 5,
          "parallel assignments reserved a shared or already cached input "
          "twice");
      naim::controller::ValidateTrainingStoragePolicy(
          {{"reserve_gib", 32},
           {"reserve_percent", 10},
           {"automatic_cleanup", true}});
      rejects(
          [&] {
            naim::controller::ValidateTrainingStoragePolicy(
                {{"reserve_percent", -1}});
          },
          "a negative storage reserve was accepted");
      rejects(
          [&] {
            naim::controller::ValidateTrainingStoragePolicy(
                {{"delete_canonical", true}});
          },
          "a local storage policy accepted canonical deletion");
    }
    // An unchanged prepared input retains its original canonical publication.
    // Its own worker receipt has no new aggregate publication or report file.
    auto prepared_job = job;
    prepared_job.id = "prepared-existing-input";
    prepared_job.status = "completed";
    prepared_job.output_root =
        "/compute/training/workflows/prepared-run/" + prepared_job.id;
    auto prepared_config = Json::parse(prepared_job.training_config_json);
    prepared_config["executor_inputs"] = {
        {"artifact", artifacts.Resolve(sha, "store01", true)}};
    prepared_job.training_config_json = prepared_config.dump();
    store.UpsertModelTrainingJob(prepared_job);
    auto prepared_model = model;
    prepared_model["path"] = prepared_job.output_root + "/model";
    prepared_model["manifest_path"] =
        prepared_job.output_root + "/manifests/model.json";
    prepared_model["verified_node"] = "compute";
    auto prepared_assignment = original;
    prepared_assignment.plane_name = "training:" + prepared_job.id;
    prepared_assignment.desired_state_json =
        Json{{"job_id", prepared_job.id}}.dump();
    auto prepared_id = store.EnsureHostAssignment(prepared_assignment);
    Json prepared_receipt = {{"job_id", prepared_job.id},
                             {"assignment_id", prepared_id},
                             {"status", "completed"},
                             {"outputs", {{"output", prepared_model}}}};
    store.UpdateHostAssignmentStatus(prepared_id,
                                     naim::HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(
        prepared_id, Json{{"report", prepared_receipt}}.dump());
    store.UpdateHostAssignmentStatus(prepared_id,
                                     naim::HostAssignmentStatus::Applied);
    check(sqlite3_open(store.db_path().c_str(), &raw) == SQLITE_OK,
          "prepared-copy lease fixture unavailable");
    const int renewed = sqlite3_exec(
        raw,
        "INSERT OR REPLACE INTO training_execution_lease(id,owner,expires) "
        "VALUES(1,'prepared-copy-lease',CAST(strftime('%s','now') AS "
        "INTEGER)+60)",
        nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    check(renewed == SQLITE_OK,
          "prepared-copy execution lease could not renew");
    artifacts.RegisterJob(prepared_job.id, "Prepared fixture");
    ++prepared_assignment.desired_generation;
    const auto empty_id = store.EnsureHostAssignment(prepared_assignment);
    const Json empty_receipt = {{"job_id", prepared_job.id},
                                {"assignment_id", empty_id},
                                {"status", "completed"},
                                {"outputs", Json::object()}};
    store.UpdateHostAssignmentStatus(empty_id,
                                     naim::HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(empty_id,
                                       Json{{"report", empty_receipt}}.dump());
    store.UpdateHostAssignmentStatus(empty_id,
                                     naim::HostAssignmentStatus::Applied);
    rejects(
        [&] {
          artifacts.RetireWorkspace(prepared_job.id, "prepared-copy-lease");
        },
        "old registry copies replaced the current worker's file verification");
    ++prepared_assignment.desired_generation;
    prepared_id = store.EnsureHostAssignment(prepared_assignment);
    prepared_receipt["assignment_id"] = prepared_id;
    store.UpdateHostAssignmentStatus(prepared_id,
                                     naim::HostAssignmentStatus::Claimed);
    store.UpdateHostAssignmentProgress(
        prepared_id, Json{{"report", prepared_receipt}}.dump());
    store.UpdateHostAssignmentStatus(prepared_id,
                                     naim::HostAssignmentStatus::Applied);
    const auto prepared_plan =
        artifacts.RetireWorkspace(prepared_job.id, "prepared-copy-lease");
    check(prepared_plan.at("storage_node_name") == "store01" &&
              prepared_plan.at("source_assignment_id") == prepared_id &&
              prepared_plan.at("source_report_sha256") ==
                  naim::ComputeSha256Hex(prepared_receipt.dump()) &&
              !prepared_plan.at("copies").empty() &&
              std::all_of(prepared_plan.at("copies").begin(),
                          prepared_plan.at("copies").end(),
                          [&](const Json &copy) {
                            return copy.at("sha256") == sha &&
                                   copy.at("path") ==
                                       prepared_model.at("path") &&
                                   copy.at("manifest_sha256") == manifest_sha;
                          }),
          "prepared-copy retirement lost its canonical node or exact worker "
          "binding");
    check(Json::parse(store.LoadHostAssignment(prepared_id)->progress_json)
                  .at("report") == prepared_receipt,
          "prepared-copy retirement rewrote the original worker receipt");
    check(artifacts.Resolve(sha, "store01", true).at("copy_role") ==
              "canonical",
          "prepared-copy retirement lost the canonical version");
    {
      Json cleanup_source = {
          {"id", "prepared-run"},
          {"control", "stopped"},
          {"operator", {{"user_id", 3}}},
          {"graph", {{"nodes", Json::array()}, {"edges", Json::array()}}},
          {"stages",
           {{{"key", "prepared"},
             {"manual_status", "completed"},
             {"job_ids", Json::array({prepared_job.id})}}}}};
      store.UpsertModelTrainingRun({"prepared-run", cleanup_source.dump()});
      naim::controller::TrainingStorageLifecycle lifecycle(
          store, naim::test::kDefaultSettings.control.training);
      const auto preview = lifecycle.Preview(cleanup_source, 3, "");
      check(preview.at("items").size() == 1,
            "prepared source was unavailable for checked cleanup retry");
      naim::HostAssignment failed_release;
      failed_release.node_name = "compute";
      failed_release.plane_name = "training-storage-release:" + prepared_job.id;
      failed_release.assignment_type = "model-training-workspace-release";
      failed_release.desired_generation = 7;
      failed_release.desired_state_json = Json{{"plan", prepared_plan}}.dump();
      const auto failed_id = store.EnsureHostAssignment(failed_release);
      store.UpdateHostAssignmentStatus(failed_id,
                                       naim::HostAssignmentStatus::Failed);
      const auto queued =
          lifecycle.Execute("prepared-run", preview.at("id"), 3, "");
      check(queued.at("items")[0].at("dispatch_generation") == 8,
            "fresh cleanup plan reused a failed generation from another plan");
      lifecycle.Pump("prepared-copy-lease");
      bool next_generation = false;
      for (const auto &assignment : store.LoadHostAssignments(
               "compute", std::nullopt, failed_release.plane_name))
        next_generation |=
            assignment.desired_generation == 8 &&
            assignment.status == naim::HostAssignmentStatus::Pending;
      check(next_generation, "cleanup retry did not dispatch after a prior "
                             "plan exhausted its attempts");
    }

    // Interrupted input copies contain no learned state. Keep their sources
    // and worker records, then release their unregistered partial payloads.
    auto preparation = job;
    preparation.id = "failed-materialization";
    preparation.status = "failed";
    preparation.output_root =
        "/compute/training/workflows/discard-run/failed-materialization";
    auto preparation_manifest = manifest;
    preparation_manifest["id"] = "naim-files";
    preparation_manifest["operations"][0]["id"] = "materialize";
    preparation_manifest["operations"][0]["outputs"][0]["type"] = "artifact";
    auto preparation_config =
        Json{{"executor_manifest", preparation_manifest},
             {"executor_operation", "materialize"},
             {"executor_inputs",
              {{"artifact", artifacts.Resolve(sha, "store01", true)}}},
             {"gpu_ids", Json::array()},
             {"storage_publication",
              {{"format", "files-v2"}, {"node_name", "store01"}}}};
    preparation.training_config_json = preparation_config.dump();
    store.UpsertModelTrainingJob(preparation);
    auto preparation_assignment = original;
    preparation_assignment.plane_name = "training:" + preparation.id;
    preparation_assignment.desired_state_json =
        Json{{"job_id", preparation.id}}.dump();
    const auto preparation_id =
        store.EnsureHostAssignment(preparation_assignment);
    auto preparation_report = Json{{"job_id", preparation.id},
                                   {"assignment_id", preparation_id},
                                   {"status", "failed"},
                                   {"gpu_count", 0}};
    const auto save_preparation_report = [&] {
      store.UpdateHostAssignmentStatus(preparation_id,
                                       naim::HostAssignmentStatus::Claimed);
      store.UpdateHostAssignmentProgress(
          preparation_id, Json{{"report", preparation_report}}.dump());
      store.UpdateHostAssignmentStatus(preparation_id,
                                       naim::HostAssignmentStatus::Failed);
    };
    save_preparation_report();
    store.UpdateHostAssignmentStatus(preparation_id,
                                     naim::HostAssignmentStatus::Claimed);
    check(!artifacts.CanRetireWorkspace(preparation.id),
          "an unconfirmed preparation was eligible for release");
    store.UpdateHostAssignmentStatus(preparation_id,
                                     naim::HostAssignmentStatus::Failed);
    check(artifacts.CanRetireWorkspace(preparation.id),
          "a confirmed failed input copy could not be released");
    const auto preparation_plan =
        artifacts.PreviewWorkspaceRelease(preparation.id);
    check(preparation_plan.at("copies").empty() &&
              preparation_plan.at("source_report_sha256") ==
                  naim::ComputeSha256Hex(preparation_report.dump()),
          "partial input release lost its worker receipt or included results");
    for (const auto &field : {"gpu_count", "outputs", "job_id"}) {
      const auto previous = preparation_report;
      if (std::string(field) == "gpu_count")
        preparation_report[field] = 1;
      else if (std::string(field) == "outputs")
        preparation_report[field] = {{"model", model}};
      else
        preparation_report[field] = "another-job";
      save_preparation_report();
      check(!artifacts.CanRetireWorkspace(preparation.id),
            "partial preparation release accepted work or a different receipt");
      preparation_report = previous;
    }
    save_preparation_report();
    preparation_config["executor_inputs"]["artifact"]["sha256"] =
        std::string(64, 'f');
    preparation.training_config_json = preparation_config.dump();
    store.UpsertModelTrainingJob(preparation);
    rejects(
        [&] { artifacts.PreviewWorkspaceRelease(preparation.id); },
        "partial preparation release accepted an unavailable canonical source");

    auto evaluation = preparation;
    evaluation.id = "failed-evaluation";
    evaluation.output_root =
        "/compute/training/workflows/discard-run/failed-evaluation";
    auto evaluation_config = preparation_config;
    evaluation_config["executor_inputs"]["artifact"] =
        artifacts.Resolve(sha, "store01", true);
    evaluation_config["executor_manifest"]["id"] = "calculation-runtime";
    auto &evaluation_operation =
        evaluation_config["executor_manifest"]["operations"][0];
    evaluation_operation["id"] = "inspect";
    evaluation_operation["category"] = "evaluate";
    evaluation_operation["resources"]["gpu"] = true;
    evaluation_operation["outputs"] = {{{"type", "report"}},
                                       {{"type", "dataset"}}};
    evaluation_config["executor_operation"] = "inspect";
    evaluation_config["gpu_ids"] = {"0"};
    evaluation.training_config_json = evaluation_config.dump();
    store.UpsertModelTrainingJob(evaluation);
    auto evaluation_assignment = preparation_assignment;
    evaluation_assignment.plane_name = "training:" + evaluation.id;
    evaluation_assignment.desired_state_json =
        Json{{"job_id", evaluation.id}}.dump();
    const auto evaluation_id =
        store.EnsureHostAssignment(evaluation_assignment);
    auto evaluation_report = Json{{"job_id", evaluation.id},
                                  {"assignment_id", evaluation_id},
                                  {"status", "failed"},
                                  {"gpu_count", 1}};
    const auto save_evaluation_report = [&] {
      store.UpdateHostAssignmentStatus(evaluation_id,
                                       naim::HostAssignmentStatus::Claimed);
      store.UpdateHostAssignmentProgress(
          evaluation_id, Json{{"report", evaluation_report}}.dump());
      store.UpdateHostAssignmentStatus(evaluation_id,
                                       naim::HostAssignmentStatus::Failed);
    };
    save_evaluation_report();
    check(!artifacts.CanRetireWorkspace(evaluation.id),
          "a worker without unpublished-work support received a release");
    auto upgraded_capabilities = Json::parse(compute.capabilities_json);
    upgraded_capabilities["runtime_capabilities"]["training_unpublished_work_release"] = 1;
    compute.capabilities_json = upgraded_capabilities.dump();
    store.UpsertRegisteredHost(compute);
    check(artifacts.CanRetireWorkspace(evaluation.id),
          "a failed check without learned state could not be retired");
    const auto evaluation_plan =
        artifacts.PreviewWorkspaceRelease(evaluation.id);
    check(evaluation_plan.at("copies").empty() &&
              evaluation_plan.at("source_report_sha256") ==
                  naim::ComputeSha256Hex(evaluation_report.dump()),
          "failed check release lost its exact receipt");
    for (const auto *field : {"outputs", "checkpoints", "checkpoint_recovery",
                              "job_id", "assignment_id", "gpu_count"}) {
      const auto previous = evaluation_report;
      if (std::string(field) == "outputs")
        evaluation_report[field] = {{"model", model}};
      else if (std::string(field) == "checkpoint_recovery")
        evaluation_report[field] = {{"status", "verified"}};
      else if (std::string(field) == "job_id")
        evaluation_report[field] = "different-job";
      else if (std::string(field) == "assignment_id")
        evaluation_report[field] = evaluation_id + 1;
      else if (std::string(field) == "gpu_count")
        evaluation_report[field] = 2;
      else
        evaluation_report[field] = {{{"path", "native-checkpoint"}}};
      save_evaluation_report();
      check(
          !artifacts.CanRetireWorkspace(evaluation.id),
          "failed check release accepted retained work or a different receipt");
      evaluation_report = previous;
    }
    save_evaluation_report();
    evaluation_operation["category"] = "train";
    evaluation.training_config_json = evaluation_config.dump();
    store.UpsertModelTrainingJob(evaluation);
    check(!artifacts.CanRetireWorkspace(evaluation.id),
          "training with unpublished state was treated as a disposable check");
    evaluation_operation["category"] = "evaluate";
    evaluation_config["executor_inputs"]["artifact"]["sha256"] =
        std::string(64, 'f');
    evaluation.training_config_json = evaluation_config.dump();
    store.UpsertModelTrainingJob(evaluation);
    rejects([&] { artifacts.PreviewWorkspaceRelease(evaluation.id); },
            "failed check release accepted an unavailable canonical source");

  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
  std::filesystem::remove_all(directory);
  return 0;
}
