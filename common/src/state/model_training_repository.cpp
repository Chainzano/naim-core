#include "naim/state/model_training_repository.h"
#include <initializer_list>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {
namespace {

using Statement = SqliteStatement;
using sqlite_store_support::ToColumnText;

}  // namespace

ModelTrainingRepository::ModelTrainingRepository(sqlite3* db) : db_(db) {}

void ModelTrainingRepository::UpsertModelTrainingRun(
    const ModelTrainingRunRecord &run) {
  Statement statement(
      db_,
      "INSERT INTO model_training_runs(id, payload_json) VALUES(?1, ?2) "
      "ON CONFLICT(id) DO UPDATE SET payload_json = excluded.payload_json;");
  statement.BindText(1, run.id);
  statement.BindText(2, run.payload_json);
  statement.StepDone();
}

std::optional<ModelTrainingRunRecord>
ModelTrainingRepository::LoadModelTrainingRun(const std::string &id) const {
  Statement statement(
      db_, "SELECT id, payload_json FROM model_training_runs WHERE id = ?1;");
  statement.BindText(1, id);
  if (!statement.StepRow())
    return std::nullopt;
  return ModelTrainingRunRecord{ToColumnText(statement.raw(), 0),
                                ToColumnText(statement.raw(), 1)};
}

std::vector<ModelTrainingRunRecord>
ModelTrainingRepository::LoadModelTrainingRuns(
    bool pending_workflows_only) const {
  std::string sql = "SELECT id, payload_json FROM model_training_runs";
  if (pending_workflows_only)
    sql += " WHERE json_type(payload_json, '$.graph') = 'object'"
           " AND COALESCE(json_extract(payload_json, '$.hidden'), 0) = 0"
           " AND COALESCE(json_extract(payload_json, '$.workflow_finished'), "
           "0) = 0";
  sql += " ORDER BY id DESC;";
  Statement statement(db_, sql);
  std::vector<ModelTrainingRunRecord> runs;
  while (statement.StepRow()) {
    runs.push_back(
        {ToColumnText(statement.raw(), 0), ToColumnText(statement.raw(), 1)});
  }
  return runs;
}

std::vector<ModelTrainingRunRecord>
ModelTrainingRepository::LoadPendingTrainingStoragePins() const {
  // Read graph inputs and recovery pins without saved executor results or logs.
  Statement query(db_, R"SQL(
    SELECT id,json_object(
      'control','running',
      'graph',json_extract(payload_json,'$.graph'),
      'stages',json((SELECT json_group_array(json_patch('{}',json_object(
        'key',json_extract(value,'$.key'),
        'manual_status',json_extract(value,'$.manual_status'),
        'branch_skipped',json_extract(value,'$.branch_skipped'),
        'recovery_input',json_extract(value,'$.recovery_input')
      ))) FROM json_each(payload_json,'$.stages')))
    ) FROM model_training_runs
    WHERE json_type(payload_json,'$.graph')='object'
      AND json_extract(payload_json,'$.control')='running'
      AND COALESCE(json_extract(payload_json,'$.workflow_finished'),0)=0
      AND COALESCE(json_extract(payload_json,'$.hidden'),0)=0
  )SQL");
  std::vector<ModelTrainingRunRecord> runs;
  while (query.StepRow())
    runs.push_back(
        {ToColumnText(query.raw(), 0), ToColumnText(query.raw(), 1)});
  return runs;
}

std::vector<ModelTrainingRunRecord>
ModelTrainingRepository::LoadModelTrainingRunSummaries() const {
  // Project before transport and JSON decoding. Saved executor manifests and
  // action results can be large and are not needed to derive History status.
  const auto object = [](const std::string &document,
                         std::initializer_list<const char *> keys) {
    std::string sql = "json_patch('{}',json_object(";
    for (const auto *key : keys) {
      if (!sql.ends_with("("))
        sql += ",";
      sql += "'" + std::string(key) + "',json(" + document + " -> '$." + key +
             "')";
    }
    return sql + "))";
  };
  const auto stage =
      object("value", {"key", "label", "job_ids", "manual_status", "confirmed",
                       "confirmation_required", "budget_wait",
                       "recovery_pending", "resource_wait", "release_progress",
                       "controller_check", "reused", "branch_skipped"});
  auto run =
      object("payload_json",
             {"id", "output_name", "created_at", "updated_at", "control",
              "error_message", "hidden", "operator", "registered_by_user_id",
              "workflow_finished"});
  Statement statement(
      db_, "SELECT id,json_set(" + run +
               ",'$.stages',json((SELECT json_group_array(json(" + stage +
               ")) FROM json_each(payload_json,'$.stages')))) FROM "
               "model_training_runs ORDER BY id DESC;");
  std::vector<ModelTrainingRunRecord> runs;
  while (statement.StepRow())
    runs.push_back(
        {ToColumnText(statement.raw(), 0), ToColumnText(statement.raw(), 1)});
  return runs;
}

void ModelTrainingRepository::UpsertModelTrainingJob(const ModelTrainingJobRecord& job) {
  Statement statement(
      db_,
      "INSERT INTO model_training_jobs("
      "id, status, phase, method, runner_profile, model_id, base_model_path, "
      "dataset_source, dataset_format, node_name, output_root, output_name, "
      "adapter_artifact_path, progress_store_path, training_config_json, "
      "error_message, hidden, created_at, updated_at) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19) "
      "ON CONFLICT(id) DO UPDATE SET "
      "status = excluded.status, "
      "phase = excluded.phase, "
      "method = excluded.method, "
      "runner_profile = excluded.runner_profile, "
      "model_id = excluded.model_id, "
      "base_model_path = excluded.base_model_path, "
      "dataset_source = excluded.dataset_source, "
      "dataset_format = excluded.dataset_format, "
      "node_name = excluded.node_name, "
      "output_root = excluded.output_root, "
      "output_name = excluded.output_name, "
      "adapter_artifact_path = excluded.adapter_artifact_path, "
      "progress_store_path = excluded.progress_store_path, "
      "training_config_json = excluded.training_config_json, "
      "error_message = excluded.error_message, "
      "hidden = excluded.hidden, "
      "created_at = excluded.created_at, "
      "updated_at = excluded.updated_at;");
  statement.BindText(1, job.id);
  statement.BindText(2, job.status);
  statement.BindText(3, job.phase);
  statement.BindText(4, job.method);
  statement.BindText(5, job.runner_profile);
  statement.BindText(6, job.model_id);
  statement.BindText(7, job.base_model_path);
  statement.BindText(8, job.dataset_source);
  statement.BindText(9, job.dataset_format);
  statement.BindText(10, job.node_name);
  statement.BindText(11, job.output_root);
  statement.BindText(12, job.output_name);
  statement.BindText(13, job.adapter_artifact_path);
  statement.BindText(14, job.progress_store_path);
  statement.BindText(15, job.training_config_json);
  statement.BindText(16, job.error_message);
  statement.BindInt(17, job.hidden ? 1 : 0);
  statement.BindText(18, job.created_at);
  statement.BindText(19, job.updated_at);
  statement.StepDone();
}

std::optional<ModelTrainingJobRecord> ModelTrainingRepository::LoadModelTrainingJob(
    const std::string& job_id) const {
  Statement statement(
      db_,
      "SELECT id, status, phase, method, runner_profile, model_id, base_model_path, "
      "dataset_source, dataset_format, node_name, output_root, output_name, "
      "adapter_artifact_path, progress_store_path, training_config_json, "
      "error_message, hidden, created_at, updated_at "
      "FROM model_training_jobs WHERE id = ?1;");
  statement.BindText(1, job_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadModelTrainingJob(statement.raw());
}

std::vector<ModelTrainingJobRecord> ModelTrainingRepository::LoadModelTrainingJobs(
    const std::optional<std::string>& status) const {
  std::string sql =
      "SELECT id, status, phase, method, runner_profile, model_id, base_model_path, "
      "dataset_source, dataset_format, node_name, output_root, output_name, "
      "adapter_artifact_path, progress_store_path, training_config_json, "
      "error_message, hidden, created_at, updated_at "
      "FROM model_training_jobs";
  if (status.has_value()) {
    sql += " WHERE status = ?1";
  }
  sql += " ORDER BY created_at DESC, id DESC;";
  Statement statement(db_, sql);
  if (status.has_value()) {
    statement.BindText(1, *status);
  }
  std::vector<ModelTrainingJobRecord> jobs;
  while (statement.StepRow()) {
    jobs.push_back(ReadModelTrainingJob(statement.raw()));
  }
  return jobs;
}

bool ModelTrainingRepository::DeleteModelTrainingJob(const std::string& job_id) {
  Statement owner(db_, "DELETE FROM model_training_job_owners WHERE job_id = ?1;");
  owner.BindText(1, job_id);
  owner.StepDone();
  Statement statement(db_, "DELETE FROM model_training_jobs WHERE id = ?1;");
  statement.BindText(1, job_id);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void ModelTrainingRepository::SaveModelTrainingJobOwner(const std::string& job_id,
                                                        int owner_user_id) {
  Statement statement(
      db_,
      "INSERT INTO model_training_job_owners(job_id, owner_user_id) VALUES(?1, ?2) "
      "ON CONFLICT(job_id) DO UPDATE SET owner_user_id = excluded.owner_user_id;");
  statement.BindText(1, job_id);
  statement.BindInt(2, owner_user_id);
  statement.StepDone();
}

int ModelTrainingRepository::LoadModelTrainingJobOwner(const std::string& job_id) const {
  Statement statement(
      db_, "SELECT owner_user_id FROM model_training_job_owners WHERE job_id = ?1;");
  statement.BindText(1, job_id);
  return statement.StepRow() ? sqlite3_column_int(statement.raw(), 0) : 0;
}

ModelTrainingJobRecord ModelTrainingRepository::ReadModelTrainingJob(sqlite3_stmt* statement) {
  ModelTrainingJobRecord job;
  job.id = ToColumnText(statement, 0);
  job.status = ToColumnText(statement, 1);
  job.phase = ToColumnText(statement, 2);
  job.method = ToColumnText(statement, 3);
  job.runner_profile = ToColumnText(statement, 4);
  job.model_id = ToColumnText(statement, 5);
  job.base_model_path = ToColumnText(statement, 6);
  job.dataset_source = ToColumnText(statement, 7);
  job.dataset_format = ToColumnText(statement, 8);
  job.node_name = ToColumnText(statement, 9);
  job.output_root = ToColumnText(statement, 10);
  job.output_name = ToColumnText(statement, 11);
  job.adapter_artifact_path = ToColumnText(statement, 12);
  job.progress_store_path = ToColumnText(statement, 13);
  job.training_config_json = ToColumnText(statement, 14);
  job.error_message = ToColumnText(statement, 15);
  job.hidden = sqlite3_column_int(statement, 16) != 0;
  job.created_at = ToColumnText(statement, 17);
  job.updated_at = ToColumnText(statement, 18);
  return job;
}

}  // namespace naim
