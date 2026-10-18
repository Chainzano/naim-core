#include "training/training_artifacts.h"
#include "training/training_executor_contract.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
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
    const int original_id = store.EnsureHostAssignment(original);
    store.UpdateHostAssignmentStatus(original_id,
                                     naim::HostAssignmentStatus::Claimed);
    const Json report = {
        {"job_id", job.id},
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
    const auto plan = artifacts.RetireWorkspace(job.id, "lease");
    check(artifacts.RetireWorkspace(job.id, "lease") == plan,
          "repeated retirement changed its source plan");
    rejects([&] { artifacts.Resolve(sha, "compute", true); },
            "a retiring local copy remained eligible for CUDA admission");
    check(artifacts.Resolve(sha, "compute", false).at("node_name") ==
              "store01",
          "retirement lost its canonical storage location");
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
        copies.size() == 2 && std::count_if(copies.begin(), copies.end(),
                                            [](const Json &copy) {
                                              return copy.at("state") ==
                                                     "released";
                                            }) == 1,
        "release removed the immutable version or changed its canonical copy");
    job.status = "stopped";
    store.UpsertModelTrainingJob(job);
    rejects([&] { artifacts.RetireWorkspace(job.id, "lease"); },
            "an unfinished attempt was released");
  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
  std::filesystem::remove_all(directory);
  return 0;
}
