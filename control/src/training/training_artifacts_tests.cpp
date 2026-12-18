#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_native_artifacts.h"
#include "naim/control/training/training_recovery.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>

int training_artifacts_tests() {
  using Json = nlohmann::json;
  using naim::controller::TrainingArtifacts;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-artifact-versions-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto check = [](bool ok, const char *message) {
    if (!ok)
      throw std::runtime_error(message);
  };
  const auto rejects = [&](auto call, const char *message) {
    bool failed = false;
    try {
      call();
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed, message);
  };
  try {
    naim::ControllerStore store((root / "controller.sqlite").string());
    store.Initialize();
    naim::RegisteredHostRecord storage;
    storage.node_name = "store01";
    storage.registration_state = "registered";
    storage.storage_role_enabled = true;
    storage.capabilities_json = R"({"storage_root":"/storage"})";
    store.UpsertRegisteredHost(storage);
    TrainingArtifacts artifacts(store);
    const auto descriptor = [](const std::string &job, const std::string &kind,
                               char digest, Json dependencies = Json::array()) {
      const auto path = "/compute/" + job;
      return Json{{"artifact_contract_version", 2},
                  {"kind", kind},
                  {"format", "fixture-v2"},
                  {"sha256", std::string(64, digest)},
                  {"dependencies", dependencies},
                  {"size_bytes", 32},
                  {"file_count", 1},
                  {"path", path + "/data"},
                  {"manifest_path", path + "/manifests/data.json"},
                  {"manifest_relative_path", "manifests/data.json"},
                  {"manifest_sha256", std::string(64, 'e')}};
    };
    const auto job = [&](const std::string &id, const std::string &node,
                         const Json &outputs, bool complete = true,
                         const Json &replicas = Json::array(),
                         bool files = false,
                         const std::string &outcome = "completed",
                         bool recovered = false) {
      naim::ModelTrainingJobRecord record;
      record.id = id;
      record.output_name = id;
      record.status = outcome;
      record.node_name = node;
      record.output_root = "/compute/" + id;
      record.training_config_json =
          files ? Json{{"storage_publication",
                        {{"format", "files-v2"}, {"node_name", "store01"}}}}
                      .dump()
                : "{}";
      store.UpsertModelTrainingJob(record);
      naim::HostAssignment assignment;
      assignment.node_name = node;
      assignment.plane_name = "training:" + id;
      assignment.assignment_type = "model-training-run";
      assignment.desired_state_json = Json{{"job_id", id}}.dump();
      store.EnqueueHostAssignments({assignment});
      const auto saved =
          store.LoadHostAssignments(node, std::nullopt, assignment.plane_name)
              .back();
      store.UpdateHostAssignmentStatus(saved.id,
                                       naim::HostAssignmentStatus::Claimed);
      Json publication =
          files ? Json{{"type", "files-v2"},
                       {"status", "verified"},
                       {"node_name", "store01"}}
                : Json{{"status", "verified"},
                       {"node_name", "store01"},
                       {"relative_path", "training/" + id + "/result.tar"},
                       {"archive_sha256",
                        naim::ComputeSha256Hex(id + "-archive")}};
      store.UpdateHostAssignmentProgress(
          saved.id, Json{{"report",
                          {{"job_id", id},
                           {"assignment_id", saved.id},
                           {"status", outcome},
                           {"checkpoint_recovery",
                            recovered ? Json{{"status", "verified"},
                                             {"mode", "full_state"}}
                                      : Json::object()},
                           {"outputs", outputs},
                           {"materialized_replicas", replicas},
                           {"storage_publication", publication}}}}
                        .dump());
      if (complete)
        store.UpdateHostAssignmentStatus(
            saved.id, outcome == "failed"
                          ? naim::HostAssignmentStatus::Failed
                          : naim::HostAssignmentStatus::Applied);
    };
    auto data = descriptor("data-job", "dataset", 'a');
    data["observations"] = {{"peak_bytes", 10}};
    job("data-job", "compute", {{"data", data}});
    artifacts.RegisterJob("data-job", "Source version");
    Json dependency = {{"key", "dataset"},
                       {"kind", "dataset"},
                       {"format", "fixture-v2"},
                       {"sha256", data.at("sha256")}};
    auto cache =
        descriptor("cache-job", "cache", 'b', Json::array({dependency}));
    cache["dependency_bindings"] = {{"dataset", {{"path", "/private/key"}}}};
    job("cache-job", "compute", {{"features", cache}});
    artifacts.RegisterJob("cache-job", "Encoded features");
    auto selected = artifacts.Resolve(cache.at("sha256"), "compute", true);
    check(selected.at("dependency_bindings").at("dataset").at("path") ==
              data.at("path"),
          "a producer-supplied dependency path replaced the trusted version "
          "registry");
    auto inputs = Json{{"features", selected}};
    inputs["features"]["path"] = "/private/injected";
    inputs["features"].update({{"workflow_run_id", "checked-run"},
                               {"workflow_stage_id", "selected-cache"},
                               {"workflow_output_key", "features"},
                               {"workflow_result_id", selected.at("sha256")}});
    Json configuration;
    naim::controller::PrepareTrainingExecutorInputs(
        store, "new-node", "/storage/preparation", inputs, configuration,
        false);
    check(
        inputs.at("features").at("workflow_run_id") == "checked-run" &&
            inputs.at("features").at("workflow_stage_id") == "selected-cache" &&
            inputs.at("features").at("workflow_output_key") == "features" &&
            inputs.at("features").at("workflow_result_id") ==
                selected.at("sha256"),
        "resolving a replica lost the graph edge's immutable source identity");
    const Json measured_model = {{"kind", "model"},
                                 {"workflow_stage_id", "saved-model"},
                                 {"workflow_output_key", "output"},
                                 {"workflow_result_id", std::string(64, 'c')}};
    const Json retained_check = {
        {"kind", "report"},
        {"candidate_id", std::string(64, 'c')},
        {"evaluation", {{"wer", 0.2}}},
        {"model_source",
         {{"source_stage_id", nullptr}, {"source_result_id", nullptr}}}};
    const auto restored_check = naim::controller::WithTrainingModelReportOrigin(
        retained_check, measured_model);
    check(restored_check.at("model_source").at("source_stage_id") ==
                  "saved-model" &&
              restored_check.at("model_source").at("source_result_id") ==
                  measured_model.at("workflow_result_id") &&
              restored_check.at("evaluation") ==
                  retained_check.at("evaluation"),
          "retained measurements lost their exact model origin or changed "
          "their values");
    rejects(
        [&] {
          auto wrong_model = measured_model;
          wrong_model["workflow_result_id"] = std::string(64, 'd');
          naim::controller::WithTrainingModelReportOrigin(retained_check,
                                                          wrong_model);
        },
        "retained measurements were rebound to a different model");
    auto comparison = retained_check;
    comparison["dataset_manifest_sha256"] = "development-data";
    comparison["split"] = "validation";
    auto checked_candidate = restored_check;
    checked_candidate["dataset_manifest_sha256"] = "development-data";
    checked_candidate["split"] = "validation";
    check(naim::controller::WithTrainingModelReportOrigin(comparison,
                                                          checked_candidate)
                  .at("model_source") == restored_check.at("model_source"),
          "a retained comparison lost its checked candidate model origin");
    rejects(
        [&] {
          checked_candidate["dataset_manifest_sha256"] = "different-data";
          naim::controller::WithTrainingModelReportOrigin(comparison,
                                                          checked_candidate);
        },
        "a comparison inherited model evidence from different data");
    check(configuration.at("executor_archives").size() == 2 &&
              inputs.at("features").contains("transfer") &&
              inputs.at("features")
                  .at("dependency_bindings")
                  .at("dataset")
                  .contains("transfer") &&
              inputs.at("features").at("path") != "/private/injected",
          "CPU preparation did not resolve and transfer the complete trusted "
          "dependency graph");
    rejects(
        [&] {
          naim::controller::PrepareTrainingExecutorInputs(
              store, "new-node", "/storage/preparation", inputs, configuration,
              true);
        },
        "GPU dispatch accepted dependencies without local checked copies");
    rejects([&] { artifacts.Resolve(cache.at("sha256"), "buildhost", true); },
            "GPU work resolved a dependency tree from another node");
    auto relocated_data = descriptor("data-copy", "dataset", 'a');
    relocated_data["observations"] = {{"peak_bytes", 20}};
    relocated_data["manifest_sha256"] = std::string(64, 'f');
    job("data-copy", "buildhost", {{"data", relocated_data}});
    artifacts.RegisterJob("data-copy", "Relocated source");
    auto relocated_cache =
        descriptor("cache-copy", "cache", 'b', Json::array({dependency}));
    job("cache-copy", "buildhost", {{"features", relocated_cache}});
    artifacts.RegisterJob("cache-copy", "Relocated features");
    artifacts.RegisterJob("cache-copy", "Repeated registration");
    selected = artifacts.Resolve(cache.at("sha256"), "buildhost", true);
    check(selected.at("dependency_bindings")
                  .at("dataset")
                  .at("observations")
                  .at("peak_bytes") == 20,
          "copy measurements were lost or treated as immutable content");
    check(selected.at("path") == relocated_cache.at("path") &&
              selected.at("dependency_bindings").at("dataset").at("path") ==
                  relocated_data.at("path"),
          "relocation changed content identity or kept a foreign dependency "
          "path");
    auto versions = artifacts.List();
    check(versions.size() == 2, "copies created duplicate content versions");
    for (const auto &version : versions)
      check(version.at("replicas").size() == 2,
            "repeated registration created another physical replica record");
    auto first_copy = descriptor("two-ports", "dataset", 'a');
    auto second_copy = first_copy;
    second_copy["path"] = "/compute/two-ports/second-data";
    second_copy["manifest_path"] = "/compute/two-ports/manifests/second.json";
    second_copy["manifest_relative_path"] = "manifests/second.json";
    job("two-ports", "compute",
        {{"first", first_copy}, {"second", second_copy}});
    artifacts.RegisterJob("two-ports", "Two outputs with the same bytes");
    for (const auto &version : artifacts.List())
      if (version.at("sha256") == data.at("sha256"))
        check(version.at("replicas").size() == 4,
              "distinct output copies changed one content version into "
              "conflicting versions");
    auto conflicting =
        descriptor("conflicting", "cache", 'b', Json::array({dependency}));
    conflicting["family"] = "changed";
    job("conflicting", "compute", {{"features", conflicting}});
    rejects(
        [&] { artifacts.RegisterJob("conflicting", "Changed metadata"); },
        "the same artifact identity accepted conflicting immutable metadata");
    auto outside = descriptor("outside", "model", 'c');
    outside["path"] = "/private/key";
    job("outside", "compute", {{"model", outside}});
    rejects(
        [&] { artifacts.RegisterJob("outside", "Outside output"); },
        "an arbitrary path outside the assignment became a checked replica");
    auto independent = descriptor("incomplete-batch", "model", 'c');
    auto missing =
        descriptor("incomplete-batch", "cache", 'd',
                   Json::array({{{"key", "missing"},
                                 {"kind", "dataset"},
                                 {"format", "fixture-v2"},
                                 {"sha256", std::string(64, 'f')}}}));
    job("incomplete-batch", "compute",
        {{"first", independent}, {"last", missing}});
    rejects(
        [&] {
          artifacts.RegisterJob("incomplete-batch", "Atomic registration");
        },
        "unknown dependencies registered a partially valid output batch");
    rejects([&] { artifacts.Resolve(std::string(64, 'c'), "compute", true); },
            "a failed batch retained an earlier version insert");
    auto unfinished = descriptor("unconfirmed", "model", 'c');
    job("unconfirmed", "compute", {{"model", unfinished}}, false);
    rejects([&] { artifacts.RegisterJob("unconfirmed", "No final receipt"); },
            "an unconfirmed assignment registered a ready artifact");
    check(artifacts.List().size() == 2,
          "failed registration changed existing versions");
    auto copied_data = descriptor("rebound", "dataset", 'a');
    copied_data["path"] = "/compute/rebound/dependencies/data";
    auto copied_cache =
        descriptor("rebound", "cache", 'b', Json::array({dependency}));
    copied_cache["path"] = "/compute/rebound/dependencies/cache";
    copied_cache["manifest_path"] = "/compute/rebound/manifests/cache.json";
    copied_cache["manifest_relative_path"] = "manifests/cache.json";
    copied_cache["producer_job_id"] = "cache-job";
    copied_cache["assignment_id"] = 123;
    auto view = descriptor("rebound", "dataset", 'c',
                           Json::array({dependency,
                                        {{"key", "features"},
                                         {"kind", "cache"},
                                         {"format", "fixture-v2"},
                                         {"sha256", cache.at("sha256")}}}));
    view["path"] = "/compute/rebound/view";
    view["manifest_path"] = "/compute/rebound/manifests/view.json";
    view["manifest_relative_path"] = "manifests/view.json";
    job("rebound", "hpc2", {{"view", view}}, true,
        Json::array({copied_data, copied_cache}));
    artifacts.RegisterJob("rebound", "Prepared dependency tree");
    const auto rebound = artifacts.Resolve(view.at("sha256"), "hpc2", true);
    check(rebound.at("dependency_bindings").at("dataset").at("path") ==
                  copied_data.at("path") &&
              rebound.at("dependency_bindings").at("features").at("path") ==
                  copied_cache.at("path"),
          "checked sibling copies were not available to the next GPU action");
    auto file_output = descriptor("file-publication", "model", 'd');
    file_output["storage_publication"] = {
        {"type", "files-v2"},
        {"status", "verified"},
        {"node_name", "store01"},
        {"payload_kind", "directory"},
        {"payload_relative_path",
         "training/artifacts/v2/" + std::string(64, 'd') + "/payload"},
        {"manifest_relative_path",
         "training/artifacts/manifests/" + std::string(64, 'e') + ".json"},
        {"manifest_sha256", file_output.at("manifest_sha256")},
        {"size_bytes", 32},
        {"file_count", 1}};
    job("file-publication", "compute", {{"model", file_output}}, true,
        Json::array(), true);
    artifacts.RegisterJob("file-publication", "Direct file publication");
    const auto direct =
        artifacts.Resolve(std::string(64, 'd'), "compute", true);
    check(direct.at("storage_publication") ==
              file_output.at("storage_publication"),
          "file publication lost its canonical payload and manifest paths");
    const auto change_receipt = [&](const std::string &id, auto change) {
      const auto assignment =
          store.LoadHostAssignments("compute", std::nullopt, "training:" + id)
              .back();
      auto progress = Json::parse(assignment.progress_json);
      change(progress.at("report"));
      store.UpdateHostAssignmentStatus(assignment.id,
                                       naim::HostAssignmentStatus::Claimed);
      store.UpdateHostAssignmentProgress(assignment.id, progress.dump());
      store.UpdateHostAssignmentStatus(assignment.id,
                                       naim::HostAssignmentStatus::Applied);
    };
    auto retried = descriptor("publication-retry", "model", 'd');
    retried["storage_publication"] = file_output.at("storage_publication");
    job("publication-retry", "compute", {{"model", retried}}, true,
        Json::array(), true, "stopped");
    change_receipt("publication-retry", [](Json &report) {
      report["status"] = "publishing";
      report["compute_status"] = "stopped";
      report["stop_reason"] = "time_limit";
    });
    artifacts.RegisterJob("publication-retry", "Retained publication retry");
    check(artifacts.CanRetireWorkspace("publication-retry"),
          "verified retained publication could not release its workspace");
    change_receipt("publication-retry", [](Json &report) {
      report["storage_publication"]["status"] = "publishing";
    });
    rejects([&] { artifacts.RegisterJob("publication-retry", "Unverified"); },
            "intermediate publication registered unfinished storage output");
    check(!artifacts.CanRetireWorkspace("publication-retry"),
          "unfinished publication allowed workspace retirement");
    change_receipt("publication-retry", [](Json &report) {
      report["storage_publication"]["status"] = "verified";
      report["compute_status"] = "completed";
    });
    rejects(
        [&] { artifacts.RegisterJob("publication-retry", "Wrong outcome"); },
        "publication accepted a different terminal compute outcome");

    const auto copied_receipt = [&](const std::string &id, auto change) {
      auto copy = descriptor(id, "model", 'd');
      copy["storage_publication"] = direct.at("storage_publication");
      copy["verified_node"] = "compute";
      change(copy);
      job(id, "compute", {{"output", copy}}, true, Json::array(), true);
      auto saved = *store.LoadModelTrainingJob(id);
      auto config = Json::parse(saved.training_config_json);
      config["executor_operation"] = "materialize";
      config["executor_inputs"] = {{"artifact", direct}};
      saved.training_config_json = config.dump();
      store.UpsertModelTrainingJob(saved);
      change_receipt(id,
                     [](Json &report) { report.erase("storage_publication"); });
    };
    copied_receipt("prepared-existing", [](Json &) {});
    artifacts.RegisterJob("prepared-existing", "Prepared registered input");
    artifacts.RegisterJob("prepared-existing", "Idempotent prepared copy");
    copied_receipt("prepared-graph-context", [](Json &copy) {
      copy.update({{"workflow_run_id", "new-run"},
                   {"workflow_stage_id", "saved-input"},
                   {"workflow_output_key", "output"},
                   {"workflow_result_id", std::string(64, 'd')}});
    });
    artifacts.RegisterJob("prepared-graph-context", "Same content in a new graph");
    check(!artifacts.Resolve(std::string(64, 'd'), "", false).contains("workflow_run_id"),
          "graph edge context changed immutable content metadata");
    bool prepared_registered = false;
    for (const auto &version : artifacts.List())
      if (version.at("sha256") == std::string(64, 'd'))
        for (const auto &copy : version.at("replicas"))
          prepared_registered |=
              copy.at("path") == "/compute/prepared-existing/data";
    check(prepared_registered,
          "prepared input copy was not registered for downstream CUDA work");
    for (const std::string field : {"sha256", "manifest_sha256", "path",
                                    "verified_node", "storage_publication"}) {
      const auto id = "prepared-forged-" + field;
      copied_receipt(id, [&](Json &copy) {
        if (field == "storage_publication")
          copy[field]["node_name"] = "other-storage";
        else if (field == "path")
          copy[field] = "/private/outside";
        else if (field == "verified_node")
          copy[field] = "other-node";
        else
          copy[field] = std::string(64, 'f');
      });
      rejects([&] { artifacts.RegisterJob(id, "Forged prepared copy"); },
              "prepared copy accepted an unbound identity, path or receipt");
    }
    copied_receipt("prepared-unselected", [](Json &) {});
    auto unselected_job = *store.LoadModelTrainingJob("prepared-unselected");
    auto unselected_config = Json::parse(unselected_job.training_config_json);
    unselected_config["executor_inputs"] = Json::object();
    unselected_job.training_config_json = unselected_config.dump();
    store.UpsertModelTrainingJob(unselected_job);
    rejects([&] { artifacts.RegisterJob("prepared-unselected", "Unselected"); },
            "prepared copy registered content outside the selected input tree");
    copied_receipt("prepared-unregistered-storage", [](Json &) {});
    auto unknown_job =
        *store.LoadModelTrainingJob("prepared-unregistered-storage");
    auto unknown_config = Json::parse(unknown_job.training_config_json);
    unknown_config["executor_inputs"]["artifact"]["storage_publication"]
                  ["report_relative_path"] = "unregistered-report.json";
    unknown_job.training_config_json = unknown_config.dump();
    store.UpsertModelTrainingJob(unknown_job);
    change_receipt(unknown_job.id, [&](Json &report) {
      report["outputs"]["output"]["storage_publication"] =
          unknown_config["executor_inputs"]["artifact"]["storage_publication"];
    });
    rejects(
        [&] { artifacts.RegisterJob(unknown_job.id, "Unknown storage proof"); },
        "input metadata replaced an independently registered storage proof");
    auto file_inputs =
        Json{{"first", direct}, {"second", Json::array({direct, direct})}};
    file_inputs["first"]["path"] = "/private/ignored";
    Json file_configuration;
    naim::controller::PrepareTrainingExecutorInputs(
        store, "other-compute", "/other/assignment", file_inputs,
        file_configuration, false);
    auto shared_input = Json{{"artifact", direct}};
    Json shared_configuration;
    naim::controller::PrepareTrainingExecutorInputs(
        store, "compute", "/compute/shared-consumer", shared_input,
        shared_configuration, false);
    check(shared_configuration.at("executor_files").empty(),
          "a shared local input scheduled another file acquisition");
    auto owned_input = Json{{"artifact", direct}};
    Json owned_configuration = {{"executor_owned_inputs", true}};
    naim::controller::PrepareTrainingExecutorInputs(
        store, "compute", "/compute/owned-consumer", owned_input,
        owned_configuration, false);
    check(
        owned_configuration.at("executor_files").size() == 1 &&
            owned_input.at("artifact").at("transfer").at("type") ==
                "files-v2" &&
            owned_configuration.at("executor_files")[0].at("target_root") ==
                "/compute/owned-consumer/inputs/" + std::string(64, 'd'),
        "a materialization input did not schedule an owned checked cache view");
    check(file_configuration.at("executor_archives").empty() &&
              file_configuration.at("executor_files").size() == 1 &&
              file_inputs.at("first").at("transfer").at("type") == "files-v2" &&
              file_configuration.at("executor_files")[0].at("target_root") ==
                  "/other/assignment/inputs/" + std::string(64, 'd') &&
              file_configuration.at("executor_files")[0].at(
                  "manifest_source_path") ==
                  "/storage/training/artifacts/manifests/" +
                      std::string(64, 'e') + ".json" &&
              file_inputs.at("first").at("path") != "/private/ignored",
          "file preparation did not use compact trusted canonical locations or "
          "deduplicate inputs");
    auto mismatch = descriptor("file-mismatch", "model", 'f');
    mismatch["storage_publication"] = file_output.at("storage_publication");
    job("file-mismatch", "compute", {{"model", mismatch}}, true, Json::array(),
        true);
    rejects(
        [&] { artifacts.RegisterJob("file-mismatch", "Wrong publication"); },
        "a file publication for different content was accepted");
    auto forged = descriptor("file-forged", "model", 'f');
    forged["storage_publication"] = file_output.at("storage_publication");
    forged["storage_publication"]["node_name"] = "compute";
    job("file-forged", "compute", {{"model", forged}}, true, Json::array(),
        true);
    rejects([&] { artifacts.RegisterJob("file-forged", "Wrong storage"); },
            "an executor selected storage outside the managed assignment");
    job("native-dataset", "store01", Json::object(), false);
    auto native_job = *store.LoadModelTrainingJob("native-dataset");
    native_job.method = "dataset_prepare";
    native_job.runner_profile = "speech-data";
    native_job.output_root = "/storage/native-dataset";
    store.UpsertModelTrainingJob(native_job);
    const auto native_assignment =
        store
            .LoadHostAssignments("store01", std::nullopt,
                                 "training:native-dataset")
            .back();
    store.UpdateHostAssignmentProgress(
        native_assignment.id,
        Json{{"report",
              {{"job_id", native_job.id},
               {"assignment_id", native_assignment.id},
               {"status", "completed"},
               {"artifact_type", "speech_dataset"},
               {"dataset_path", native_job.output_root},
               {"inspection", {{"valid", true}}},
               {"dataset_sources", Json::array()},
               {"dataset_artifact",
                {{"manifest_sha256", std::string(64, 'a')}}}}}}
            .dump());
    store.UpdateHostAssignmentStatus(native_assignment.id,
                                     naim::HostAssignmentStatus::Applied);
    const auto native_sources =
        naim::controller::TrainingNativeArtifactSources(store);
    check(native_sources.size() == 1 &&
              native_sources[0].at("kind") == "dataset" &&
              native_sources[0].at("manifest_sha256") == std::string(64, 'a'),
          "native source selection did not use a completed checked result");
    check(naim::controller::ResolveTrainingNativeArtifactSource(
              store, native_sources[0].at("id"), "store01")
                  .at("source_path") == native_job.output_root,
          "native source selection changed its recorded copy path");
    rejects(
        [&] {
          naim::controller::ResolveTrainingNativeArtifactSource(
              store, native_sources[0].at("id"), "compute");
        },
        "native adoption selected a foreign source path");
    native_job.hidden = true;
    store.UpsertModelTrainingJob(native_job);
    check(naim::controller::TrainingNativeArtifactSources(store).empty(),
          "a hidden native result remained selectable");
    auto checkpoint = descriptor("failed-checkpoint", "checkpoint", '7');
    checkpoint["recovery_mode"] = "full_state";
    checkpoint["step"] = 3;
    Json recovery_config = {
        {"executor_operation", "train"},
        {"executor_parameters", {{"max_steps", 10}, {"learning_rate", .0001}}},
        {"gpu_ids", Json::array({"0"})},
        {"executor_inputs", {{"model", file_output}, {"dataset", data}}},
        {"storage_publication",
         {{"format", "files-v2"}, {"node_name", "store01"}}},
        {"executor_manifest",
         {{"image", "example.invalid/native@sha256:" + std::string(64, 'a')},
          {"operations",
           Json::array(
               {{{"id", "train"},
                 {"inputs",
                  Json::array(
                      {{{"key", "model"}, {"type", "model"}},
                       {{"key", "dataset"}, {"type", "dataset"}},
                       {{"key", "checkpoint"},
                        {"type", "checkpoint"},
                        {"required", false},
                        {"formats", Json::array({"fixture-v2"})}}})}}})}}}};
    auto &native_manifest = recovery_config["executor_manifest"];
    native_manifest.update({{"schema_version", 1},
                            {"id", "native-fixture"},
                            {"version", "1"},
                            {"label", "Native fixture"},
                            {"description", "Native state contract checks."}});
    auto &native_operation = native_manifest["operations"][0];
    native_operation.update(
        {{"label", "Train fixture"},
         {"description", "Exercise recovery without model computation."},
         {"entrypoint", Json::array({"python3", "/runtime/train.py"})},
         {"outputs", Json::array({{{"key", "model"},
                                   {"type", "model"},
                                   {"label", "Model"},
                                   {"description", "Saved weights."}}})},
         {"parameters",
          {{"type", "object"},
           {"additionalProperties", false},
           {"properties",
            {{"max_steps",
              {{"type", "integer"},
               {"minimum", 1},
               {"title", "Steps"},
               {"description", "Optimizer step limit."}}},
             {"learning_rate",
              {{"type", "number"},
               {"exclusiveMinimum", 0},
               {"title", "Learning rate"},
               {"description", "Parameter update size."}}}}}}},
         {"resources",
          {{"gpu", true},
           {"min_gpu_memory_mb", 0},
           {"min_host_memory_mb", 1},
           {"min_disk_mb", 1}}}});
    for (auto &port : native_operation["inputs"]) {
      port["label"] = port.at("key");
      port["description"] = "Checked recovery input.";
    }
    naim::controller::ValidateTrainingExecutor(native_manifest);
    checkpoint["recovery_context"] = {
        {"schema_version", 2},
        {"framework", "fixture"},
        {"image", recovery_config.at("executor_manifest").at("image")},
        {"operation", "train"},
        {"parameters", recovery_config.at("executor_parameters")},
        {"gpu_count", 1},
        {"inputs", Json::array({{{"key", "dataset"},
                                 {"kind", "dataset"},
                                 {"format", "fixture-v2"},
                                 {"sha256", data.at("sha256")}},
                                {{"key", "model"},
                                 {"kind", "model"},
                                 {"format", "fixture-v2"},
                                 {"sha256", file_output.at("sha256")}}})}};
    const auto canonical = [](Json &item) {
      item["storage_publication"] = {
          {"type", "files-v2"},
          {"status", "verified"},
          {"node_name", "store01"},
          {"payload_kind", "directory"},
          {"payload_relative_path", "training/artifacts/v2/" +
                                        item.at("sha256").get<std::string>() +
                                        "/payload"},
          {"manifest_relative_path",
           "training/artifacts/manifests/" +
               item.at("manifest_sha256").get<std::string>() + ".json"},
          {"manifest_sha256", item.at("manifest_sha256")},
          {"file_count", item.at("file_count")},
          {"size_bytes", item.at("size_bytes")}};
    };
    canonical(checkpoint);
    job("failed-checkpoint", "compute", {{"checkpoint", checkpoint}}, true,
        Json::array(), true, "failed", true);
    auto interrupted = *store.LoadModelTrainingJob("failed-checkpoint");
    interrupted.runner_profile = "naim-executor";
    interrupted.training_config_json = recovery_config.dump();
    store.UpsertModelTrainingJob(interrupted);
    artifacts.RegisterJob("failed-checkpoint", "Interrupted native training");
    check(artifacts.Resolve(checkpoint.at("sha256"), "compute", true)
                      .at("kind") == "checkpoint" &&
              store.LoadModelTrainingJob("failed-checkpoint")->status ==
                  "failed",
          "checkpoint registration changed failed computation into success");
    const auto state_version = checkpoint.at("sha256").get<std::string>();
    Json recovery_stage = {
        {"job_ids", Json::array({"file-publication", "failed-checkpoint"})},
        {"recovery_outputs",
         {{"file-publication", {{"model", file_output}}},
          {"failed-checkpoint", {{"checkpoint", checkpoint}}}}}};
    const Json recovery_job = {{"node_name", "compute"},
                               {"training_config", recovery_config}};
    const auto options = naim::controller::TrainingRecoveryOptions(
        store, recovery_stage, recovery_job);
    check(options.size() == 2 &&
              std::all_of(options.begin(), options.end(),
                          [](const auto &option) {
                            return option.at("compatible").template get<bool>();
                          }),
          "verified native state and model weights did not have separate "
          "recovery choices");
    const auto native_option =
        std::find_if(options.begin(), options.end(), [](const auto &option) {
          return option.at("mode") == "full_state";
        });
    check(native_option != options.end() &&
              native_option->at("parameters") ==
                  recovery_config.at("executor_parameters") &&
              native_option->at("gpu_count") == 1,
          "native recovery did not expose its saved settings and GPU count");
    const auto restored = naim::controller::ResolveTrainingRecoveryInput(
        store, recovery_stage, recovery_config, "compute", "full_state",
        state_version);
    check(naim::controller::TrainingRecoveryPort(
              recovery_config, restored, "full_state") == "checkpoint" &&
              naim::controller::TrainingRecoveryPort(
                  recovery_config, file_output, "weights_only") == "model",
          "native state and model weights resolved to the same optimizer "
          "semantics");
    for (const auto &field : {"parameters", "image", "gpu_count", "dataset"}) {
      auto changed = recovery_config;
      if (std::string(field) == "parameters")
        changed["executor_parameters"]["max_steps"] = 11;
      if (std::string(field) == "image")
        changed["executor_manifest"]["image"] = "different";
      if (std::string(field) == "gpu_count")
        changed["gpu_ids"] = Json::array({"0", "3"});
      if (std::string(field) == "dataset")
        changed["executor_inputs"]["dataset"]["sha256"] = std::string(64, '9');
      rejects(
          [&] {
            naim::controller::TrainingRecoveryPort(changed, restored,
                                                   "full_state");
          },
          "native recovery accepted changed input versions, settings or "
          "runtime");
    }
    rejects(
        [&] {
          naim::controller::ResolveTrainingRecoveryInput(
              store, Json::object(), recovery_config, "compute", "full_state",
              state_version);
        },
        "a recovery request selected state outside this action's recorded "
        "attempts");
    check(naim::controller::TrainingRecoverySourceConfiguration(
              store, recovery_stage, state_version)
                  .at("executor_parameters") ==
              recovery_config.at("executor_parameters"),
          "older native state lost its original training settings");
    for (const auto &name : {"failed-model", "failed-weights",
                             "failed-unverified", "failed-unconfirmed"}) {
      auto invalid = descriptor(name, "checkpoint", '8');
      invalid["recovery_mode"] = "full_state";
      invalid["step"] = 3;
      canonical(invalid);
      if (std::string(name) == "failed-model")
        invalid["kind"] = "model";
      if (std::string(name) == "failed-weights")
        invalid["recovery_mode"] = "weights_only";
      job(name, "compute", {{"checkpoint", invalid}},
          std::string(name) != "failed-unconfirmed", Json::array(), true,
          "failed", std::string(name) != "failed-unverified");
      rejects(
          [&] { artifacts.RegisterJob(name, "Invalid failed output"); },
          "a failed attempt registered incomplete or unconfirmed model state");
    }

    // Historical receipts cannot restore deleted content. A new checked worker
    // publication after the cleanup cutoff can restore the same immutable
    // version.
    sqlite3 *raw = nullptr;
    check(sqlite3_open(store.db_path().c_str(), &raw) == SQLITE_OK,
          "open retirement fixture");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> fixture_db(
        raw, sqlite3_close);
    {
      naim::SqliteStatement retired(
          raw, "INSERT INTO training_artifact_tombstones "
               "VALUES(?1,'fixture-cleanup','released',?2)");
      retired.BindText(1, file_output.at("sha256"));
      int cutoff = 0;
      for (const auto &assignment : store.LoadHostAssignments("compute"))
        cutoff = std::max(cutoff, assignment.id);
      retired.BindInt(2, cutoff);
      retired.StepDone();
    }
    rejects([&] { artifacts.RegisterJob("file-publication", "Old receipt"); },
            "an old receipt restored deleted weights");
    rejects(
        [&] { artifacts.Resolve(file_output.at("sha256"), "compute", false); },
        "removed weights remained resolvable");
    job("file-publication", "compute", {{"model", file_output}}, true,
        Json::array(), true);
    artifacts.RegisterJob("file-publication", "Fresh checked publication");
    check(artifacts.Resolve(file_output.at("sha256"), "compute", false)
                  .at("sha256") == file_output.at("sha256"),
          "a new checked publication could not restore an immutable version");

  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}
