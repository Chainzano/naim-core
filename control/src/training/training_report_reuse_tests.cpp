#include "naim/control/training/training_report_reuse.h"
#include "naim/control/training/training_service.h"
#include <chrono>
#include <filesystem>
#include <stdexcept>

int training_report_reuse_tests() {
  using namespace naim::controller;
  using Json = nlohmann::json;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-report-reuse-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  struct Cleanup {
    std::filesystem::path root;
    ~Cleanup() { std::filesystem::remove_all(root); }
  } cleanup{root};
  auto check = [](bool condition, const char *message) {
    if (!condition)
      throw std::runtime_error(message);
  };
  naim::ControllerStore store((root / "state.sqlite").string());
  store.Initialize();
  const std::string image = "registry/check@sha256:" + std::string(64, 'a');
  const std::string model(64, 'b'), data(64, 'c');
  const Json operation{
      {"id", "evaluate"},
      {"category", "evaluate"},
      {"check_action", "evaluate"},
      {"entrypoint", {"python3", "check.py"}},
      {"outputs", Json::array({{{"key", "report"}, {"type", "report"}}})}};
  Json config{{"executor_manifest",
               {{"id", "fixture"},
                {"image", image},
                {"operations", Json::array({operation})}}},
              {"executor_operation", "evaluate"},
              {"gpu_ids", {"0"}},
              {"executor_parameters", {{"split", "test"}, {"seed", 42}}},
              {"executor_inputs",
               {{"model",
                 {{"artifact_contract_version", 2},
                  {"kind", "model"},
                  {"format", "fixture"},
                  {"sha256", model},
                  {"path", "/old/model"},
                  {"workflow_stage_id", "old-model"},
                  {"workflow_result_id", model}}},
                {"dataset",
                 {{"artifact_contract_version", 2},
                  {"kind", "dataset"},
                  {"format", "fixture"},
                  {"sha256", data},
                  {"path", "/old/data"}}}}}};
  config["executor_inputs"]["baseline"] = {{"kind", "report"},
                                           {"complete", true},
                                           {"node_name", "buildhost"},
                                           {"workflow_run_id", "source-run"},
                                           {"evaluation", {{"wer", .25}}}};
  naim::ModelTrainingJobRecord source;
  source.id = "source-run-check-0";
  source.node_name = "buildhost";
  source.status = "completed";
  source.runner_profile = "naim-executor";
  source.training_config_json = config.dump();
  store.UpsertModelTrainingJob(source);
  Json source_run{
      {"id", "source-run"},
      {"operator", {{"user_id", 7}}},
      {"stages", Json::array({{{"job_ids", Json::array({source.id})}}})}};
  store.UpsertModelTrainingRun({"source-run", source_run.dump()});
  naim::HostAssignment assignment;
  assignment.node_name = "buildhost";
  assignment.plane_name = "training:" + source.id;
  assignment.assignment_type = "model-training-run";
  assignment.desired_state_json = "{}";
  store.EnqueueHostAssignments({assignment});
  const int id =
      store.LoadHostAssignments("buildhost", std::nullopt, assignment.plane_name)
          .back()
          .id;
  Json report{
      {"status", "completed"},
      {"job_id", source.id},
      {"assignment_id", id},
      {"executor_id", "fixture"},
      {"executor_image", image},
      {"outputs",
       {{"report",
         {{"kind", "report"},
          {"complete", true},
          {"evidence_version", 2}, {"load_verified", true},
          {"candidate_id", model},
          {"evaluation", {{"wer", .125}}},
          {"model_source",
           {{"source_stage_id", "old-model"}, {"source_result_id", model}}}}}}},
      {"materialized_replicas", Json::array({{{"path", "/old/model"}}})}};
  auto save_report = [&] {
    store.UpdateHostAssignmentStatus(id, naim::HostAssignmentStatus::Claimed);
    check(
        store.UpdateHostAssignmentProgress(id, Json{{"report", report}}.dump()),
        "checked report fixture was not saved");
    store.UpdateHostAssignmentStatus(id, naim::HostAssignmentStatus::Applied);
  };
  save_report();
  Json current{{"node_name", "buildhost"}, {"training_config", config}};
  auto &inputs = current["training_config"]["executor_inputs"];
  inputs["model"]["path"] = "/new/model";
  inputs["model"]["workflow_stage_id"] = "new-model";
  inputs["dataset"]["path"] = "/new/data";
  inputs["baseline"]["workflow_run_id"] = "new-run";
  const Json run{{"id", "new-run"}, {"operator", {{"user_id", 7}}}};
  check(TrainingReportReuseIdentity(current) ==
            TrainingReportReuseIdentity(
                Json{{"node_name", "buildhost"}, {"training_config", config}}),
        "physical paths or workflow origin prevented immutable report reuse");
  const auto reused = FindReusableTrainingReport(store, run, current);
  check(reused && reused->at("job_id") == source.id,
        "matching checked report was not reused");
  check(reused->at("report")
                .at("outputs")
                .at("report")
                .at("model_source")
                .at("source_stage_id") == "new-model",
        "reused measurement kept a different graph's model origin");
  check(!reused->at("report").contains("materialized_replicas"),
        "reused report introduced obsolete physical copies");
  check(reused->at("report").at("outputs").at("report").at("node_name") ==
            "buildhost",
        "reused report lost the normal inline output node context");
  for (const auto &pointer :
       {"/training_config/executor_parameters/split",
        "/training_config/executor_parameters/seed",
        "/training_config/executor_inputs/model/sha256",
        "/training_config/executor_inputs/dataset/sha256",
        "/training_config/executor_inputs/baseline/evaluation/wer",
        "/training_config/executor_manifest/image", "/node_name",
        "/training_config/gpu_ids/0"}) {
    auto changed = current;
    changed[Json::json_pointer(pointer)] = "different";
    check(!FindReusableTrainingReport(store, run, changed),
          "changed computation reused an incompatible report");
  }
  auto profile = current;
  profile["training_config"]["executor_inputs"]["model"]["profile_only"] = true;
  check(!FindReusableTrainingReport(store, run, profile),
        "a resource profile reused a final acceptance report");
  auto other_owner = run;
  other_owner["operator"]["user_id"] = 8;
  check(!FindReusableTrainingReport(store, other_owner, current),
        "report reuse crossed owners");
  source_run["stages"][0]["job_ids"] = Json::array();
  store.UpsertModelTrainingRun({"source-run", source_run.dump()});
  check(!FindReusableTrainingReport(store, run, current),
        "job-name prefix replaced actual owned-run membership");
  source_run["stages"][0]["job_ids"] = Json::array({source.id});
  store.UpsertModelTrainingRun({"source-run", source_run.dump()});
  report["executor_image"] = "different";
  save_report();
  check(!FindReusableTrainingReport(store, run, current),
        "different worker image receipt was accepted");
  report["executor_image"] = image;
  const auto complete_report = report;
  report["outputs"]["report"]["complete"] = false;
  save_report();
  check(!FindReusableTrainingReport(store, run, current),
        "incomplete report was reused");
  report = nullptr;
  save_report();
  check(!FindReusableTrainingReport(store, run, current),
        "missing historical report was reused");
  report = complete_report;
  report["outputs"]["report"] = nullptr;
  save_report();
  check(!FindReusableTrainingReport(store, run, current),
        "invalid historical output was reused");
  report = complete_report;
  report["status"] = nullptr;
  save_report();
  check(!FindReusableTrainingReport(store, run, current),
        "invalid historical status was reused");
  check(!TrainingReportReuseIdentity(Json::object()),
        "invalid historical configuration enabled reuse");
  auto benchmark = current;
  benchmark["training_config"]["executor_manifest"]["operations"][0].erase(
      "check_action");
  check(!TrainingReportReuseIdentity(benchmark),
        "undeclared timing operation enabled automatic reuse");
  auto file_output = current;
  file_output["training_config"]["executor_manifest"]["operations"][0]
             ["outputs"][0]["type"] = "model";
  check(!TrainingReportReuseIdentity(file_output),
        "model-producing operation enabled report reuse");
  // The copied report is a completed result. Its source job is provenance,
  // not a live dependency that may change or disappear in later maintenance.
  Json cached_run = {
      {"id", "cached-run"},
      {"control", "running"},
      {"budget", {{"limit_hours", 0}}},
      {"stages", Json::array({{{"key", "check"},
                               {"label", "Check"},
                               {"manual_status", "completed"},
                               {"reused", true},
                               {"job_ids", Json::array({source.id})},
                               {"result", reused->at("report")}}})}};
  store.UpsertModelTrainingRun({"cached-run", cached_run.dump()});
  source.status = "failed";
  store.UpsertModelTrainingJob(source);
  ControllerRequestSupport support;
  TrainingService service(support, {});
  const auto response = service.ReadRun(
      TrainingCaller::Component("training.report-reuse-tests"), store.db_path(), "cached-run");
  check(response.outcome == ServiceOutcome::Ok &&
            response.payload.at("run").at("status") == "completed",
        "report reuse still depended on the source job's live status");
  return 0;
}
