#include "naim/control/training/training_report_reuse.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include <algorithm>
#include <memory>
#include <sqlite3.h>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::ToColumnText;

Json InputIdentity(const Json &input) {
  if (input.is_object() && input.contains("artifact_contract_version")) {
    if (input.at("artifact_contract_version") != 2 ||
        !input.contains("sha256") || !input.contains("kind") ||
        !input.contains("format"))
      throw std::invalid_argument(
          "Report reuse needs immutable input versions.");
    return {{"artifact_contract_version", 2},
            {"sha256", input.at("sha256")},
            {"kind", input.at("kind")},
            {"profile_only", input.value("profile_only", false)},
            {"quality_dataset_id", input.value("quality_dataset_id", std::string{})},
            {"format", input.at("format")}};
  }
  if (input.is_object()) {
    auto identity = Json::object();
    for (auto it = input.begin(); it != input.end(); ++it)
      if (it.key() != "workflow_run_id" && it.key() != "workflow_stage_id" &&
          it.key() != "workflow_result_id" &&
          it.key() != "workflow_output_key" && it.key() != "model_source")
        identity[it.key()] = InputIdentity(it.value());
    return identity;
  }
  if (input.is_array()) {
    auto identity = Json::array();
    for (const auto &item : input)
      identity.push_back(InputIdentity(item));
    return identity;
  }
  return input;
}

bool OwnsJob(const Json &run, const std::string &job, int owner) {
  if (run.value("operator", Json::object()).value("user_id", 0) != owner)
    return false;
  for (const auto &stage : run.value("stages", Json::array()))
    for (const auto &id : stage.value("job_ids", Json::array()))
      if (id == job)
        return true;
  return false;
}

void BindReportOrigins(Json &outputs, const Json &inputs) {
  for (auto &output : outputs) {
    if (!output.contains("candidate_id"))
      continue;
    for (const auto &input : inputs)
      if (input.is_object() &&
          input.value("sha256", Json(nullptr)) == output.at("candidate_id") &&
          input.contains("workflow_stage_id") &&
          input.contains("workflow_result_id"))
        output["model_source"] = {
            {"source_stage_id", input.at("workflow_stage_id")},
            {"source_result_id", input.at("workflow_result_id")},
            {"source_handle", input.value("workflow_output_key", "output")}};
  }
}
} // namespace

std::optional<Json> TrainingReportReuseIdentity(const Json &job) {
  try {
    const auto &config = job.at("training_config");
    if (!config.contains("executor_manifest") ||
        config.contains("executor_credential_envelope") ||
        !config.value("executor_mounts", Json::array()).empty())
      return std::nullopt;
    const auto &executor = config.at("executor_manifest");
    const auto found =
        std::find_if(executor.at("operations").begin(),
                     executor.at("operations").end(), [&](const Json &op) {
                       return op.at("id") == config.at("executor_operation");
                     });
    if (found == executor.at("operations").end() ||
        found->value("check_action", std::string{}) != "evaluate" ||
        found->value("category", std::string{}) != "evaluate" ||
        found->at("outputs").empty() ||
        !std::all_of(
            found->at("outputs").begin(), found->at("outputs").end(),
            [](const Json &port) { return port.at("type") == "report"; }))
      return std::nullopt;
    auto operation = *found;
    operation.erase(
        "check_action"); // Admission policy does not change computation.
    return Json{{"executor_id", executor.at("id")},
                {"image", executor.at("image")},
                {"operation", operation},
                {"node_name", job.at("node_name")},
                {"gpu_ids", config.value("gpu_ids", Json::array())},
                {"lora_peer_node", config.value("lora_peer_node", std::string{})},
                {"lora_peer_gpu", config.value("lora_peer_gpu", std::string("0"))},
                {"parameters", config.at("executor_parameters")},
                {"inputs", InputIdentity(config.at("executor_inputs"))}};
  } catch (const Json::exception &) {
    return std::nullopt;
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
}

std::optional<Json> FindReusableTrainingReport(ControllerStore &store,
                                               const Json &run,
                                               const Json &job) {
  const auto identity = TrainingReportReuseIdentity(job);
  const int owner = run.value("operator", Json::object()).value("user_id", 0);
  if (!identity || owner <= 0)
    return std::nullopt;
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(store.db_path().c_str(), &raw, SQLITE_OPEN_READONLY,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Checked report storage is unavailable.");
  }
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
  sqlite3_busy_timeout(raw, 10000);
  Statement jobs(
      raw,
      "SELECT id,training_config_json FROM model_training_jobs WHERE "
      "status='completed' "
      "AND runner_profile='naim-executor' AND node_name=?1 "
      "AND json_valid(training_config_json) "
      "AND json_extract(training_config_json,'$.executor_manifest.image')=?2 "
      "AND json_extract(training_config_json,'$.executor_operation')=?3 "
      "ORDER BY updated_at DESC,id DESC");
  jobs.BindText(1, job.at("node_name"));
  jobs.BindText(2, identity->at("image"));
  jobs.BindText(3, job.at("training_config").at("executor_operation"));
  while (jobs.StepRow()) {
    try {
      const auto id = ToColumnText(jobs.raw(), 0);
      const auto configuration = Json::parse(ToColumnText(jobs.raw(), 1));
      const Json previous{{"node_name", job.at("node_name")},
                          {"training_config", configuration}};
      if (TrainingReportReuseIdentity(previous) != identity)
        continue;
      Statement source(
          raw, "SELECT id,payload_json FROM model_training_runs "
               "WHERE ?1 LIKE id || '-%' ORDER BY length(id) DESC LIMIT 1");
      source.BindText(1, id);
      if (!source.StepRow())
        continue;
      const auto source_run = Json::parse(ToColumnText(source.raw(), 1));
      if (!OwnsJob(source_run, id, owner))
        continue;
      const auto source_job = store.LoadModelTrainingJob(id);
      if (!source_job)
        continue;
      auto assignments = store.LoadHostAssignments(
          source_job->node_name, std::nullopt, "training:" + id);
      const auto latest = std::max_element(
          assignments.begin(), assignments.end(),
          [](const auto &a, const auto &b) { return a.id < b.id; });
      if (latest == assignments.end() ||
          latest->assignment_type != "model-training-run" ||
          latest->status != HostAssignmentStatus::Applied)
        continue;
      const auto progress = Json::parse(latest->progress_json, nullptr, false);
      if (!progress.is_object())
        continue;
      auto report = progress.value("report", Json::object());
      if (!report.is_object())
        continue;
      const auto outputs = report.value("outputs", Json::object());
      if (report.value("status", std::string{}) != "completed" ||
          report.value("compute_status", std::string("completed")) !=
              "completed" ||
          report.value("executor_id", std::string{}) !=
              identity->at("executor_id").get<std::string>() ||
          report.value("executor_image", std::string{}) !=
              identity->at("image").get<std::string>() ||
          report.value("job_id", std::string{}) != id ||
          report.value("assignment_id", 0) != latest->id ||
          report.value("dry_run", false) || !outputs.is_object() ||
          outputs.empty() ||
          !std::all_of(outputs.begin(), outputs.end(), [](const Json &output) {
            return output.is_object() &&
                   output.value("kind", std::string{}) == "report" &&
                   output.value("complete", false) &&
                   !output.contains("path") &&
                   (!output.contains("load_verified") ||
                    (output.value("evidence_version", 0) == 2 &&
                     output.value("load_verified", false)));
          }))
        continue;
      BindReportOrigins(report["outputs"],
                        job.at("training_config").at("executor_inputs"));
      for (auto &output : report["outputs"])
        output["node_name"] = job.at("node_name");
      // Only inline measured reports are reused. Physical source copies stay
      // owned by their original job and must not enter this run's cleanup.
      report.erase("materialized_replicas");
      report.erase("storage_publication");
      return Json{{"job_id", id},
                  {"run_id", ToColumnText(source.raw(), 0)},
                  {"report", report}};
    } catch (const Json::exception &) {
      // An invalid historical candidate is a cache miss. It must not fail
      // a new graph or reduce the checks required from a fresh executor.
      continue;
    }
  }
  return std::nullopt;
}
} // namespace naim::controller
