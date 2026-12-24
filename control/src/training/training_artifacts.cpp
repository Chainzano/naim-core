#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/runtime/training_workspace_policy.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/model_training_repository.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;

std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
void Digest(const Json &value) {
  if (!value.is_string())
    throw std::invalid_argument("The artifact has no SHA-256 identity.");
  const auto text = value.get<std::string>();
  if (text.size() != 64 || !std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    throw std::invalid_argument(
        "The artifact needs a lowercase SHA-256 identity.");
}
bool ReviveRemovedArtifact(sqlite3 *db, const std::string &sha,
                           int verified_assignment_id) {
  Statement deleted(db, "SELECT state,cutoff_assignment_id FROM "
                        "training_artifact_tombstones WHERE sha256=?1");
  deleted.BindText(1, sha);
  if (!deleted.StepRow())
    return false;
  if (ToColumnText(deleted.raw(), 0) != "released" ||
      verified_assignment_id <= sqlite3_column_int(deleted.raw(), 1))
    throw std::invalid_argument("This version needs a new checked publication "
                                "after its cleanup finishes.");
  Statement clear(db, "DELETE FROM training_artifact_tombstones "
                      "WHERE sha256=?1 AND state='released'");
  clear.BindText(1, sha);
  clear.StepDone();
  return true;
}
std::string Relative(const std::string &text) {
  const std::filesystem::path path(text);
  if (text.empty() || path.is_absolute() ||
      path.lexically_normal().generic_string() != text ||
      text.find('\\') != std::string::npos ||
      text.find('\0') != std::string::npos ||
      std::any_of(path.begin(), path.end(),
                  [](const auto &part) { return part == ".." || part == "."; }))
    throw std::invalid_argument("The artifact has an invalid contained path.");
  return text;
}
std::string Within(const std::string &text, const std::string &root) {
  const std::filesystem::path path(text), parent(root);
  if (!path.is_absolute() || !parent.is_absolute() ||
      parent.lexically_normal() == "/")
    throw std::invalid_argument(
        "The artifact producer has an invalid output directory.");
  const auto relative = path.lexically_normal()
                            .lexically_relative(parent.lexically_normal())
                            .generic_string();
  return Relative(relative);
}
void References(const Json &value) {
  if (!value.is_array() || value.size() > 256)
    throw std::invalid_argument(
        "An artifact can have at most 256 typed dependencies.");
  std::set<std::string> keys;
  for (const auto &reference : value) {
    if (!reference.is_object() || reference.size() != 4 ||
        !reference.at("key").is_string() || !reference.at("kind").is_string() ||
        reference.at("kind").get<std::string>().empty() ||
        !reference.at("format").is_string())
      throw std::invalid_argument("Complete each typed artifact dependency.");
    const auto key = reference.at("key").get<std::string>();
    const auto alpha = [](char c) {
      return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9');
    };
    if (key.empty() || key.size() > 128 || !alpha(key.front()) ||
        !std::all_of(key.begin(), key.end(),
                     [&](char c) {
                       return alpha(c) || c == '.' || c == '_' || c == '-';
                     }) ||
        !keys.insert(key).second)
      throw std::invalid_argument(
          "Artifact dependency keys must be distinct contained names.");
    Digest(reference.at("sha256"));
  }
}
Json Metadata(Json value) {
  for (const auto *key :
       {"files", "path", "path_kind", "manifest_path", "manifest_sha256",
        "artifact_relative_path", "manifest_relative_path",
        "storage_publication", "node_name", "verified_node", "transfer",
        "dependency_bindings", "producer_job_id", "assignment_id",
        "observations", "copy_role", "source_controller", "workflow_run_id",
        "workflow_stage_id", "workflow_output_key", "workflow_result_id"})
    value.erase(key);
  auto &references = value.at("dependencies");
  std::sort(references.begin(), references.end(),
            [](const auto &a, const auto &b) {
              return a.at("key").template get<std::string>() <
                     b.at("key").template get<std::string>();
            });
  return value;
}
bool SelectedCopy(const Json &inputs, const Json &output, std::size_t depth,
                  std::size_t &visits) {
  if (depth >= 32 || ++visits > 4096)
    throw std::invalid_argument("The selected input tree is too large.");
  if (!inputs.is_object() && !inputs.is_array())
    return false;
  if (inputs.is_object() && inputs.contains("artifact_contract_version")) {
    if (Metadata(inputs) == Metadata(output) &&
        inputs.value("manifest_sha256", Json()) ==
            output.at("manifest_sha256") &&
        inputs.value("storage_publication", Json()) ==
            output.at("storage_publication"))
      return true;
    return SelectedCopy(inputs.value("dependency_bindings", Json::object()),
                        output, depth + 1, visits);
  }
  return std::any_of(inputs.begin(), inputs.end(), [&](const auto &input) {
    return SelectedCopy(input, output, depth + 1, visits);
  });
}
// A retained publication retry can preserve its intermediate report status.
// Read the terminal compute outcome only after storage confirms publication.
std::string ReceiptStatus(const Json &report) {
  const auto status = report.value("status", std::string{});
  const auto compute = report.value("compute_status", std::string{});
  if (status == "publishing" &&
      (compute == "completed" || compute == "stopped") &&
      report.value("storage_publication", Json::object())
              .value("status", std::string{}) == "verified")
    return compute;
  return status;
}
std::optional<HostAssignment> LatestRun(ControllerStore &store,
                                        const ModelTrainingJobRecord &job) {
  std::optional<HostAssignment> latest;
  for (const auto &assignment : store.LoadHostAssignments(
           job.node_name, std::nullopt, "training:" + job.id))
    if (assignment.assignment_type == "model-training-run" &&
        (!latest || latest->id < assignment.id))
      latest = assignment;
  return latest;
}
Json RunReport(const HostAssignment &assignment) {
  const auto progress = Json::parse(assignment.progress_json, nullptr, false);
  const auto report =
      progress.is_object() ? progress.value("report", Json()) : Json();
  return report.is_object() ? report : Json::object();
}
bool Verified(const Json &report, const char *field) {
  const auto check = report.value(field, Json());
  return check.is_object() && check.value("status", Json()) == "verified";
}
bool DisposableExecutorWork(ControllerStore &store,
                            const ModelTrainingJobRecord &job,
                            const Json &report) {
  if (report.value("status", Json()) != job.status)
    return false;
  const auto kind = naim::ClassifyUnpublishedExecutorWork(
      Json::parse(job.training_config_json), report);
  if (kind == naim::UnpublishedExecutorWork::keep)
    return false;
  if (kind == naim::UnpublishedExecutorWork::materialization)
    return true;
  const auto host = store.LoadRegisteredHost(job.node_name);
  return host && Json::parse(host->capabilities_json)
                         .value("runtime_capabilities", Json::object())
                         .value("training_unpublished_work_release", 0) == 1;
}

bool PathReferences(const Json &value, const std::filesystem::path &root) {
  if (value.is_string()) {
    const std::filesystem::path path(value.get<std::string>());
    if (!path.is_absolute())
      return false;
    const auto relative = path.lexically_normal().lexically_relative(root);
    return !relative.empty() && !relative.is_absolute() &&
           *relative.begin() != "..";
  }
  if (value.is_array() || value.is_object())
    return std::any_of(value.begin(), value.end(), [&](const Json &child) {
      return PathReferences(child, root);
    });
  return false;
}
} // namespace

TrainingArtifacts::TrainingArtifacts(ControllerStore &store) : store_(store) {
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(store.db_path().c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Training artifact storage is unavailable.");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 5000);
  Exec(raw,
       "CREATE TABLE IF NOT EXISTS training_artifact_versions("
       "sha256 TEXT PRIMARY KEY,name TEXT NOT NULL,metadata_json TEXT NOT "
       "NULL,created_at_ms INTEGER NOT NULL);"
       "CREATE TABLE IF NOT EXISTS training_artifact_replicas("
       "id TEXT PRIMARY KEY,sha256 TEXT NOT NULL,node_name TEXT NOT NULL,"
       "replica_json TEXT NOT NULL,verified_at_ms INTEGER NOT NULL,state "
       "TEXT NOT NULL);"
       "CREATE INDEX IF NOT EXISTS training_artifact_replicas_version ON "
       "training_artifact_replicas(sha256,node_name,state);"
       "CREATE TABLE IF NOT EXISTS training_artifact_tombstones("
       "sha256 TEXT PRIMARY KEY,cleanup_id TEXT NOT NULL,state TEXT NOT "
       "NULL,cutoff_assignment_id INTEGER NOT NULL DEFAULT 0);"
       "CREATE TABLE IF NOT EXISTS training_artifact_outputs("
       "job_id TEXT NOT NULL,sha256 TEXT NOT NULL,PRIMARY KEY(job_id,sha256));"
       "CREATE TABLE IF NOT EXISTS training_workspace_releases("
       "job_id TEXT PRIMARY KEY,plan_json TEXT NOT NULL,receipt_json TEXT,"
       "state TEXT NOT NULL,updated_at_ms INTEGER NOT NULL);");
}

Json TrainingArtifacts::CanonicalReplica(const std::string &sha,
                                         const Json &copy) {
  const auto publication = copy.at("storage_publication");
  if (publication.value("type", std::string{}) != "files-v2" ||
      publication.value("status", std::string{}) != "verified")
    return nullptr;
  Digest(sha);
  Digest(publication.at("manifest_sha256"));
  const auto host = store_.LoadRegisteredHost(publication.at("node_name"));
  if (!host || host->registration_state != "registered" ||
      (!host->storage_role_enabled && host->derived_role != "storage"))
    throw std::invalid_argument("The canonical storage node is unavailable.");
  const auto capabilities = Json::parse(host->capabilities_json);
  const std::filesystem::path root(capabilities.value(
      "storage_root", capabilities.value("capacity_summary", Json::object())
                          .value("storage_root", std::string{})));
  if (!root.is_absolute() || root.lexically_normal() == "/")
    throw std::invalid_argument("Canonical storage needs its configured root.");
  const auto payload = Relative(publication.at("payload_relative_path"));
  const auto manifest = Relative(publication.at("manifest_relative_path"));
  const auto kind = publication.at("payload_kind").get<std::string>();
  const auto prefix = "training/artifacts/v2/" + sha + "/payload";
  if ((kind != "file" && kind != "directory") ||
      (kind == "directory" && payload != prefix) ||
      (kind == "file" &&
       (std::filesystem::path(payload).parent_path() != prefix ||
        std::filesystem::path(payload).filename().empty())) ||
      manifest != "training/artifacts/manifests/" +
                      publication.at("manifest_sha256").get<std::string>() +
                      ".json")
    throw std::invalid_argument(
        "The canonical copy has invalid content paths.");
  return {{"path", (root / payload).string()},
          {"path_kind", kind},
          {"node_name", host->node_name},
          {"manifest_path", (root / manifest).string()},
          {"manifest_sha256", publication.at("manifest_sha256")},
          {"artifact_relative_path", payload},
          {"manifest_relative_path", manifest},
          {"storage_publication", publication},
          {"copy_role", "canonical"}};
}

void TrainingArtifacts::CommitJob(naim::ModelTrainingJobRecord &job) {
  Exec(db_.get(), "BEGIN IMMEDIATE");
  try {
    auto configuration = Json::parse(job.training_config_json);
    if (configuration.contains("executor_manifest")) {
      auto inputs = configuration.at("executor_inputs");
      PrepareTrainingExecutorInputs(store_, job.node_name, job.output_root,
                                    inputs, configuration,
                                    job.method == "executor_run", this);
      configuration["executor_inputs"] = inputs;
    }
    Statement releases(db_.get(),
                       "SELECT plan_json FROM training_workspace_releases");
    const Json paths = {{"configuration", configuration},
                        {"model", job.base_model_path},
                        {"dataset", job.dataset_source},
                        {"output", job.output_root}};
    while (releases.StepRow()) {
      const auto plan = Json::parse(ToColumnText(releases.raw(), 0));
      if (plan.at("node_name") == job.node_name &&
          PathReferences(paths, plan.at("output_root").get<std::string>()))
        throw std::invalid_argument(
            "This workspace copy was released. Prepare its checked storage "
            "version on the execution node before use.");
    }
    job.training_config_json = configuration.dump();
    naim::ModelTrainingRepository(db_.get()).UpsertModelTrainingJob(job);
    Exec(db_.get(), "COMMIT");
  } catch (...) {
    sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}

Json TrainingArtifacts::Version(const std::string &sha) {
  Digest(sha);
  Statement q(
      db_.get(),
      "SELECT metadata_json FROM training_artifact_versions WHERE sha256=?1");
  q.BindText(1, sha);
  if (!q.StepRow())
    throw std::out_of_range(
        "The checked artifact version is unavailable. Import it before use.");
  return Json::parse(ToColumnText(q.raw(), 0));
}

void TrainingArtifacts::RegisterJob(const std::string &job_id,
                                    const std::string &name) {
  const auto job = store_.LoadModelTrainingJob(job_id);
  if (!job || (job->status != "completed" && job->status != "stopped" &&
               job->status != "failed"))
    throw std::invalid_argument(
        "Only a finished Training job can register file versions.");
  std::optional<HostAssignment> latest;
  for (const auto &assignment : store_.LoadHostAssignments(
           job->node_name, std::nullopt, "training:" + job_id))
    if (assignment.assignment_type == "model-training-run" &&
        (!latest || latest->id < assignment.id))
      latest = assignment;
  const bool failed = job->status == "failed";
  if (!latest || latest->status != (failed ? HostAssignmentStatus::Failed
                                           : HostAssignmentStatus::Applied))
    throw std::invalid_argument(
        "The artifact needs its completed worker assignment receipt.");
  const auto report = Json::parse(latest->progress_json).at("report");
  if (report.at("job_id") != job_id ||
      report.at("assignment_id") != latest->id ||
      (failed ? ReceiptStatus(report) != "failed"
              : ReceiptStatus(report) != job->status))
    throw std::invalid_argument(
        "The artifact receipt belongs to different work.");
  struct Pending {
    Json metadata;
    std::vector<Json> replicas;
    std::string name;
  };
  std::map<std::string, Pending> pending;
  const auto outputs = report.value("outputs", Json::object());
  const auto replicas = report.value("materialized_replicas", Json::array());
  if (!outputs.is_object() || !replicas.is_array() || replicas.size() > 4096)
    throw std::invalid_argument(
        "The artifact receipt has invalid outputs or dependency copies.");
  if (failed) {
    const auto recovery = report.value("checkpoint_recovery", Json::object());
    const auto publication = Json::parse(job->training_config_json)
                                 .value("storage_publication", Json::object());
    if (publication.value("format", std::string{}) != "files-v2" ||
        outputs.empty() ||
        recovery.value("status", std::string{}) != "verified" ||
        recovery.value("mode", std::string{}) != "full_state" ||
        !std::all_of(outputs.begin(), outputs.end(), [](const auto &output) {
          return output.contains("path") && output.at("path").is_string() &&
                 output.contains("step") &&
                 output.at("step").is_number_integer() &&
                 output.at("step").template get<std::int64_t>() > 0 &&
                 output.value("kind", std::string{}) == "checkpoint" &&
                 output.value("recovery_mode", std::string{}) == "full_state" &&
                 output.value("artifact_contract_version", 0) == 2;
        }))
      throw std::invalid_argument(
          "A failed attempt can register verified native checkpoints only.");
    for (const auto &copy : replicas)
      (void)Version(copy.at("sha256")); // Failed compute cannot introduce new
                                        // input model versions.
  }
  std::vector<std::pair<std::string, Json>> records;
  for (auto it = outputs.begin(); it != outputs.end(); ++it)
    records.emplace_back(it.key(), it.value());
  for (std::size_t i = 0; i < replicas.size(); ++i)
    records.emplace_back("Dependency " + std::to_string(i + 1), replicas[i]);
  for (const auto &[label, output] : records) {
    if (!output.contains("path") ||
        output.value("artifact_contract_version", Json(0)) != 2)
      continue;
    if (!output.at("artifact_contract_version").is_number_integer() ||
        !output.at("kind").is_string() ||
        output.at("kind").get<std::string>().empty() ||
        !output.at("format").is_string())
      throw std::invalid_argument(
          "Complete the version 2 artifact descriptor.");
    Digest(output.at("sha256"));
    Digest(output.at("manifest_sha256"));
    References(output.at("dependencies"));
    auto aggregate = report.value("storage_publication", Json::object());
    if (aggregate.empty()) {
      // Copying an existing input does not publish a new content version.
      // Bind the receipt to both the selected input and a trusted storage copy.
      const auto config = Json::parse(job->training_config_json);
      std::size_t visits = 0;
      if (job->status != "completed" ||
          output.value("verified_node", std::string{}) != job->node_name ||
          !SelectedCopy(config.value("executor_inputs", Json::object()), output,
                        0, visits) ||
          Version(output.at("sha256")) != Metadata(output))
        throw std::invalid_argument(
            "The prepared copy differs from its registered input version.");
      bool known_publication = false;
      Statement source(db_.get(),
                       "SELECT replica_json FROM training_artifact_replicas "
                       "WHERE sha256=?1 AND state='ready'");
      source.BindText(1, output.at("sha256"));
      while (source.StepRow()) {
        const auto copy = Json::parse(ToColumnText(source.raw(), 0));
        known_publication |=
            copy.value("storage_publication", Json::object()) ==
            output.at("storage_publication");
      }
      if (!known_publication)
        throw std::invalid_argument(
            "The prepared copy has no registered storage publication.");
      aggregate = output.at("storage_publication");
    }
    const bool files = aggregate.value("type", std::string{}) == "files-v2";
    const auto configured_publication =
        Json::parse(job->training_config_json)
            .value("storage_publication", Json::object());
    if (!files &&
        configured_publication.value("format", std::string{}) == "files-v2")
      throw std::invalid_argument(
          "This assignment must publish checked files without an archive.");
    const auto publication =
        files ? output.at("storage_publication") : aggregate;
    if (publication.at("status") != "verified")
      throw std::invalid_argument(
          "Publish the checked artifact to storage before registration.");
    if (files) {
      const auto config = Json::parse(job->training_config_json);
      const auto expected = config.at("storage_publication");
      if (aggregate.at("status") != "verified" ||
          publication.at("type") != "files-v2" ||
          expected.at("format") != "files-v2" ||
          publication.at("node_name") != expected.at("node_name") ||
          aggregate.at("node_name") != expected.at("node_name") ||
          publication.at("manifest_sha256") != output.at("manifest_sha256") ||
          publication.at("size_bytes") != output.at("size_bytes") ||
          publication.at("file_count") != output.at("file_count"))
        throw std::invalid_argument(
            "The file publication differs from its checked assignment.");
      const auto prefix = "training/artifacts/v2/" +
                          output.at("sha256").get<std::string>() + "/payload";
      const auto payload = Relative(publication.at("payload_relative_path"));
      const auto kind = publication.at("payload_kind").get<std::string>();
      if ((kind != "file" && kind != "directory") ||
          (kind == "directory" && payload != prefix) ||
          (kind == "file" &&
           payload !=
               prefix + "/" +
                   std::filesystem::path(output.at("path").get<std::string>())
                       .filename()
                       .generic_string()) ||
          Relative(publication.at("manifest_relative_path")) !=
              "training/artifacts/manifests/" +
                  output.at("manifest_sha256").get<std::string>() + ".json")
        throw std::invalid_argument(
            "The canonical file publication has invalid content paths.");
    } else {
      Digest(publication.at("archive_sha256"));
      Relative(publication.at("relative_path"));
    }
    const auto storage = store_.LoadRegisteredHost(publication.at("node_name"));
    if (!storage || storage->registration_state != "registered" ||
        (!storage->storage_role_enabled && storage->derived_role != "storage"))
      throw std::invalid_argument(
          "The artifact's canonical storage node is unavailable.");
    if (!output.at("size_bytes").is_number_integer() ||
        output.at("size_bytes") < 0 ||
        !output.at("file_count").is_number_integer() ||
        output.at("file_count") < 1)
      throw std::invalid_argument(
          "The checked artifact needs its measured file size and count.");
    const auto relative = Within(output.at("path"), job->output_root);
    const auto manifest_relative =
        Within(output.at("manifest_path"), job->output_root);
    if (output.value("manifest_relative_path", std::string{}) !=
        manifest_relative)
      throw std::invalid_argument(
          "The artifact manifest location differs from its receipt.");
    const auto metadata = Metadata(output);
    Json replica = {{"path", output.at("path")},
                    {"node_name", job->node_name},
                    {"manifest_path", output.at("manifest_path")},
                    {"manifest_sha256", output.at("manifest_sha256")},
                    {"artifact_relative_path", relative},
                    {"manifest_relative_path", manifest_relative},
                    {"storage_publication", publication},
                    {"producer_job_id", job_id},
                    {"assignment_id", latest->id}};
    if (output.contains("path_kind")) {
      if (output.at("path_kind") != "file" &&
          output.at("path_kind") != "directory")
        throw std::invalid_argument(
            "The artifact copy needs a file or directory type.");
      replica["path_kind"] = output.at("path_kind");
    }
    if (output.contains("observations")) {
      if (!output.at("observations").is_object() ||
          output.at("observations").dump().size() > 16384)
        throw std::invalid_argument(
            "Artifact copy observations must be a bounded object.");
      replica["observations"] = output.at("observations");
    }
    const auto sha = output.at("sha256").get<std::string>();
    const auto [entry, inserted] =
        pending.emplace(sha, Pending{metadata, {}, name + " · " + label});
    if (!inserted && entry->second.metadata != metadata)
      throw std::invalid_argument(
          "A job reported conflicting copies of the same artifact version.");
    entry->second.replicas.push_back(replica);
    const auto canonical = CanonicalReplica(sha, replica);
    if (!canonical.is_null())
      entry->second.replicas.push_back(canonical);
  }
  if (pending.empty())
    return;
  std::vector<std::string> roots;
  for (const auto &[sha, _] : pending)
    roots.push_back(sha);
  Exec(db_.get(), "BEGIN IMMEDIATE");
  try {
    while (!pending.empty()) {
      bool changed = false;
      for (auto item = pending.begin(); item != pending.end();) {
        bool ready = true;
        for (const auto &reference : item->second.metadata.at("dependencies")) {
          try {
            const auto dependency = Version(reference.at("sha256"));
            if (dependency.at("kind") != reference.at("kind") ||
                dependency.at("format") != reference.at("format"))
              throw std::invalid_argument(
                  "The artifact dependency kind or format changed.");
          } catch (const std::out_of_range &) {
            ready = false;
            break;
          }
        }
        if (!ready) {
          ++item;
          continue;
        }
        const bool revived =
            ReviveRemovedArtifact(db_.get(), item->first, latest->id);
        const auto now = Now();
        Statement version(db_.get(),
                          "INSERT OR IGNORE INTO training_artifact_versions "
                          "VALUES(?1,?2,?3,?4)");
        version.BindText(1, item->first);
        version.BindText(2, item->second.name);
        version.BindText(3, item->second.metadata.dump());
        version.BindInt64(4, now);
        version.StepDone();
        if (Version(item->first) != item->second.metadata)
          throw std::invalid_argument(
              "The artifact version has conflicting immutable metadata.");
        for (const auto &location : item->second.replicas) {
          bool retired = false;
          Statement released(
              db_.get(), "SELECT plan_json FROM training_workspace_releases");
          while (released.StepRow()) {
            const auto plan = Json::parse(ToColumnText(released.raw(), 0));
            retired |=
                plan.at("node_name") == location.at("node_name") &&
                PathReferences(location.at("path"),
                               plan.at("output_root").get<std::string>());
          }
          if (retired)
            continue;
          const auto replica = location.dump();
          const auto replica_id =
              naim::ComputeSha256Hex(item->first + "\n" + replica);
          Statement copy(
              db_.get(),
              "INSERT OR IGNORE INTO training_artifact_replicas "
              "VALUES(?1,?2,?3,?4,?5,'ready') ON CONFLICT(id) DO UPDATE SET "
              "state='ready',verified_at_ms=excluded.verified_at_ms "
              "WHERE training_artifact_replicas.state='released' AND ?6=1");
          copy.BindText(1, replica_id);
          copy.BindText(2, item->first);
          copy.BindText(3, location.at("node_name"));
          copy.BindText(4, replica);
          copy.BindInt64(5, now);
          copy.BindInt(6, revived ? 1 : 0);
          copy.StepDone();
        }
        item = pending.erase(item);
        changed = true;
      }
      if (!changed)
        throw std::invalid_argument(
            "Import all artifact dependencies first. Unknown or cyclic "
            "references cannot register.");
    }
    for (const auto &[name, output] : outputs.items()) {
      (void)name;
      if (output.value("artifact_contract_version", 0) != 2 ||
          !output.contains("sha256"))
        continue;
      Statement producer(
          db_.get(), "INSERT OR IGNORE INTO "
                     "training_artifact_outputs(job_id,sha256) VALUES(?1,?2)");
      producer.BindText(1, job_id);
      producer.BindText(2, output.at("sha256"));
      producer.StepDone();
    }
    for (const auto &sha : roots)
      Resolve(sha, job->node_name, false);
    Exec(db_.get(), "COMMIT");
  } catch (...) {
    sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}

bool TrainingArtifacts::CanRetireWorkspace(const std::string &job_id) {
  const auto job = store_.LoadModelTrainingJob(job_id);
  if (!job)
    return false;
  if (job->status == "completed")
    return true;
  if (job->status != "stopped" && job->status != "failed")
    return false;
  std::optional<HostAssignment> latest;
  for (const auto &assignment : store_.LoadHostAssignments(
           job->node_name, std::nullopt, "training:" + job_id))
    if (assignment.assignment_type == "model-training-run" &&
        (!latest || latest->id < assignment.id))
      latest = assignment;
  if (!latest || latest->status != (job->status == "failed"
                                        ? HostAssignmentStatus::Failed
                                        : HostAssignmentStatus::Applied))
    return false;
  const auto progress = Json::parse(latest->progress_json, nullptr, false);
  if (!progress.is_object() ||
      !progress.value("report", Json::object()).is_object())
    return false;
  const auto report = progress.value("report", Json::object());
  if (DisposableExecutorWork(store_, *job, report))
    return report.value("job_id", std::string{}) == job_id &&
           report.value("assignment_id", 0) == latest->id &&
           ReceiptStatus(report) == job->status;
  if (job->status == "failed") {
    const auto recovery = report.value("checkpoint_recovery", Json::object());
    return report.value("job_id", std::string{}) == job_id &&
           report.value("assignment_id", 0) == latest->id &&
           recovery.value("status", std::string{}) == "verified" &&
           recovery.value("mode", std::string{}) == "full_state" &&
           report.value("storage_publication", Json::object())
                   .value("status", std::string{}) == "verified";
  }
  return report.value("job_id", std::string{}) == job_id &&
         report.value("assignment_id", 0) == latest->id &&
         ReceiptStatus(report) == "stopped" &&
         report.value("stop_reason", std::string{}) == "time_limit" &&
         report.value("storage_publication", Json::object())
                 .value("status", std::string{}) == "verified";
}

std::string
TrainingArtifacts::WorkspaceReleaseState(const std::string &job_id) {
  Statement query(
      db_.get(),
      "SELECT state FROM training_workspace_releases WHERE job_id=?1");
  query.BindText(1, job_id);
  return query.StepRow() ? ToColumnText(query.raw(), 0) : std::string{};
}
Json TrainingArtifacts::WorkspaceReleaseStatus(const std::string &job_id) {
  Statement row(db_.get(), "SELECT state,updated_at_ms,plan_json FROM "
                           "training_workspace_releases WHERE job_id=?1");
  row.BindText(1, job_id);
  if (!row.StepRow())
    return Json::object();
  const auto updated = sqlite3_column_int64(row.raw(), 1);
  Json result = {{"state", ToColumnText(row.raw(), 0)},
                 {"updated_at_ms", updated}};
  if (result.at("state") != "retiring")
    return result;
  const auto plan = Json::parse(ToColumnText(row.raw(), 2));
  // Local cleanup and graph releases use different assignment plane names.
  Statement latest(db_.get(),
                   "SELECT id,status,status_message FROM host_assignments "
                   "WHERE node_name=?1 AND "
                   "assignment_type='model-training-workspace-release' AND "
                   "json_extract(desired_state_json,'$.plan.job_id')=?2 "
                   "ORDER BY id DESC LIMIT 1");
  latest.BindText(1, plan.at("node_name"));
  latest.BindText(2, job_id);
  if (!latest.StepRow()) {
    // A new plan can wait for a short time before its first assignment.
    result["stuck"] = Now() - updated > 10 * 60 * 1000;
    result["message"] = "The release has no worker assignment.";
    return result;
  }
  const auto status = ToColumnText(latest.raw(), 1);
  result["assignment_id"] = sqlite3_column_int64(latest.raw(), 0);
  result["assignment_status"] = status;
  result["message"] = ToColumnText(latest.raw(), 2);
  result["stuck"] = status == "failed" || status == "superseded";
  return result;
}
Json TrainingArtifacts::StuckWorkspaceReleases() {
  std::vector<std::string> jobs;
  {
    Statement rows(db_.get(), "SELECT job_id FROM training_workspace_releases "
                              "WHERE state='retiring' ORDER BY job_id");
    while (rows.StepRow())
      jobs.push_back(ToColumnText(rows.raw(), 0));
  }
  Json result = Json::array();
  for (const auto &job : jobs) {
    auto status = WorkspaceReleaseStatus(job);
    if (status.value("stuck", false)) {
      status["job_id"] = job;
      result.push_back(status);
    }
  }
  return result;
}
std::string TrainingArtifacts::OperatorReleaseKind(const std::string &job_id) {
  const auto job = store_.LoadModelTrainingJob(job_id);
  if (!job || CanRetireWorkspace(job_id))
    return {};
  const auto latest = LatestRun(store_, *job);
  if (!latest)
    return {};
  const auto report = RunReport(*latest);
  if (report.value("job_id", Json()) != job_id ||
      report.value("assignment_id", Json()) != latest->id)
    return {};
  if (job->status == "stopped" &&
      latest->status == HostAssignmentStatus::Applied &&
      ReceiptStatus(report) == "stopped" &&
      report.value("stop_reason", Json()) == "operator_stop" &&
      Verified(report, "storage_publication") &&
      Verified(report, "result_finalization"))
    return "manual_stop";
  if (job->status == "failed" &&
      latest->status == HostAssignmentStatus::Failed &&
      naim::ReportsNoExecutorStart(report))
    return "not_started";
  return {};
}
std::string
TrainingArtifacts::WorkspaceRetentionReason(const std::string &job_id) {
  const auto job = store_.LoadModelTrainingJob(job_id);
  if (!job)
    return "The recorded Training job is unavailable.";
  const auto kind = OperatorReleaseKind(job_id);
  if (kind == "manual_stop")
    return "An operator stopped this work. Its results are published, but "
           "other checkpoints can be unpublished. An operator must inspect "
           "the files and approve this release.";
  if (kind == "not_started")
    return "The receipt shows that the executor did not start. An operator "
           "must inspect the files and approve this release.";
  if (job->status != "stopped" && job->status != "failed")
    return "The work has not finished. Its status is " + job->status + ".";
  const auto latest = LatestRun(store_, *job);
  if (!latest || latest->status != (job->status == "failed"
                                        ? HostAssignmentStatus::Failed
                                        : HostAssignmentStatus::Applied))
    return "The worker did not confirm the final result of the last attempt.";
  const auto report = RunReport(*latest);
  if (report.value("job_id", Json()) != job_id ||
      report.value("assignment_id", Json()) != latest->id)
    return "The last attempt has no matching worker receipt.";
  if (job->status == "failed")
    return "The work failed and has no verified, published full checkpoint.";
  if (!Verified(report, "storage_publication"))
    return "The work was stopped and has no verified published results.";
  if (report.value("stop_reason", Json()) == "operator_stop")
    return "An operator stopped this work, and its result check is not "
           "verified.";
  return "The stop reason of this work does not permit its release.";
}
Json TrainingArtifacts::PreviewWorkspaceRelease(const std::string &job_id,
                                                const Json &operator_release) {
  return BuildWorkspaceRelease(job_id, {}, true, operator_release);
}
Json TrainingArtifacts::RetireWorkspace(const std::string &job_id,
                                        const std::string &execution_lease,
                                        const Json &operator_release) {
  return BuildWorkspaceRelease(job_id, execution_lease, false,
                               operator_release);
}
Json TrainingArtifacts::BuildWorkspaceRelease(
    const std::string &job_id, const std::string &execution_lease, bool preview,
    const Json &operator_release) {
  const auto job = store_.LoadModelTrainingJob(job_id);
  const auto kind = operator_release.is_null()
                        ? std::string{}
                        : operator_release.at("kind").get<std::string>();
  if (!job || (operator_release.is_null()
                   ? !CanRetireWorkspace(job_id)
                   : kind.empty() || OperatorReleaseKind(job_id) != kind))
    throw std::invalid_argument(
        "Release only completed work or verified time-limited work.");
  const auto config = Json::parse(job->training_config_json);
  if (!config.contains("executor_manifest") ||
      config.value("storage_publication", Json::object())
              .value("format", std::string{}) != "files-v2")
    throw std::invalid_argument(
        "This workspace needs checked file publication before release.");
  const auto host = store_.LoadRegisteredHost(job->node_name);
  if (!host)
    throw std::invalid_argument("The workspace node is not registered.");
  const auto capabilities = Json::parse(host->capabilities_json);
  if (!operator_release.is_null() &&
      capabilities.value("runtime_capabilities", Json::object())
              .value("training_workspace_inspection", 0) != 1)
    throw std::invalid_argument(
        "Update this worker before an operator releases the workspace.");
  const std::filesystem::path storage_root(capabilities.value(
      "storage_root", capabilities.value("capacity_summary", Json::object())
                          .value("storage_root", std::string{})));
  const auto root = std::filesystem::path(job->output_root).lexically_normal();
  const auto run_id = root.parent_path().filename().string();
  if (!storage_root.is_absolute() || storage_root.lexically_normal() == "/" ||
      root != storage_root / "training/workflows" / run_id / job_id ||
      Relative(run_id) != run_id || Relative(job_id) != job_id ||
      std::filesystem::path(run_id).has_parent_path() ||
      std::filesystem::path(job_id).has_parent_path())
    throw std::invalid_argument(
        "Release only an exact contained workflow action directory.");
  std::optional<HostAssignment> receipt;
  for (const auto &assignment : store_.LoadHostAssignments(
           job->node_name, std::nullopt, "training:" + job_id))
    if (assignment.assignment_type == "model-training-run" &&
        (!receipt || receipt->id < assignment.id))
      receipt = assignment;
  const auto disposable =
      kind == "not_started" ||
      (receipt && DisposableExecutorWork(store_, *job,
                                         Json::parse(receipt->progress_json)
                                             .value("report", Json::object())));
  if (!preview && !disposable)
    RegisterJob(job_id, job->output_name);
  Exec(db_.get(), preview ? "BEGIN" : "BEGIN IMMEDIATE");
  try {
    const auto check_lease = [&] {
      if (preview)
        return;
      Statement lease(db_.get(), "SELECT 1 FROM training_execution_lease "
                                 "WHERE id=1 AND owner=?1 AND expires>=?2");
      lease.BindText(1, execution_lease);
      lease.BindInt64(2, Now() / 1000);
      if (execution_lease.empty() || !lease.StepRow())
        throw std::invalid_argument(
            "A current workflow execution lease is required for release.");
    };
    check_lease();
    Statement previous(db_.get(),
                       "SELECT plan_json FROM training_workspace_releases "
                       "WHERE job_id=?1");
    previous.BindText(1, job_id);
    if (previous.StepRow()) {
      const auto plan = Json::parse(ToColumnText(previous.raw(), 0));
      if (plan.value("operator_release", Json()) != operator_release)
        throw std::invalid_argument(
            "This workspace already has a different release plan.");
      Exec(db_.get(), "COMMIT");
      return plan;
    }
    Statement consumers(
        db_.get(),
        "SELECT "
        "training_config_json,base_model_path,dataset_source,output_root "
        "FROM model_training_jobs WHERE node_name=?1 AND id!=?2 "
        "AND status NOT IN ('completed','failed','stopped')");
    consumers.BindText(1, job->node_name);
    consumers.BindText(2, job_id);
    while (consumers.StepRow()) {
      const Json paths = {
          {"configuration", Json::parse(ToColumnText(consumers.raw(), 0))},
          {"model", ToColumnText(consumers.raw(), 1)},
          {"dataset", ToColumnText(consumers.raw(), 2)},
          {"output", ToColumnText(consumers.raw(), 3)}};
      if (PathReferences(paths, root))
        throw std::invalid_argument(
            "Another Training action uses this workspace. Wait for it to "
            "finish before release.");
    }
    // Unstarted native operations can select a producer by job id instead of
    // an artifact hash. Retain these pins until their own consumer completes.
    const auto pins_job = [&](const auto &self, const Json &value) -> bool {
      if (value.is_string() && value == job_id)
        return true;
      if (value.is_structured())
        for (const auto &child : value)
          if (self(self, child))
            return true;
      return false;
    };
    for (const auto &record : store_.LoadPendingTrainingStoragePins()) {
      const auto run = Json::parse(record.payload_json);
      if (run.value("control", std::string{}) != "running")
        continue;
      for (const auto &stage : run.at("stages")) {
        const auto status = stage.value("manual_status", std::string{});
        if (status == "completed" || status == "skipped" ||
            stage.value("branch_skipped", false))
          continue;
        if (stage.contains("recovery_input") &&
            (PathReferences(stage.at("recovery_input"), root) ||
             pins_job(pins_job, stage.at("recovery_input"))))
          throw std::invalid_argument(
              "An unfinished recovery pins this workspace.");
        for (const auto &node :
             run.value("graph", Json::object()).value("nodes", Json::array()))
          if (node.at("id") == stage.at("key") &&
              (PathReferences(node, root) || pins_job(pins_job, node)))
            throw std::invalid_argument(
                "An unfinished graph pins this workspace.");
      }
    }
    Json copies = Json::array();
    Statement selected(db_.get(),
                       "SELECT id,sha256,replica_json FROM "
                       "training_artifact_replicas WHERE node_name=?1 "
                       "AND state='ready' ORDER BY id");
    selected.BindText(1, job->node_name);
    std::set<std::string> checked;
    std::function<void(const std::string &, std::size_t)> canonical_tree =
        [&](const std::string &sha, std::size_t depth) {
          if (depth >= 32 || checked.size() >= 4096)
            throw std::invalid_argument(
                "The canonical dependency tree is too large.");
          if (!checked.insert(sha).second)
            return;
          bool available = false;
          Statement source(
              db_.get(), "SELECT replica_json FROM training_artifact_replicas "
                         "WHERE sha256=?1 AND state='ready' ORDER BY id");
          source.BindText(1, sha);
          while (source.StepRow()) {
            const auto copy = Json::parse(ToColumnText(source.raw(), 0));
            const auto canonical = CanonicalReplica(sha, copy);
            if (canonical.is_null())
              continue;
            if (!preview) {
              Statement retain(
                  db_.get(), "INSERT OR IGNORE INTO training_artifact_replicas "
                             "VALUES(?1,?2,?3,?4,?5,'ready')");
              retain.BindText(
                  1, naim::ComputeSha256Hex(sha + "\n" + canonical.dump()));
              retain.BindText(2, sha);
              retain.BindText(3, canonical.at("node_name"));
              retain.BindText(4, canonical.dump());
              retain.BindInt64(5, Now());
              retain.StepDone();
            }
            available = true;
            break;
          }
          if (!available)
            throw std::invalid_argument(
                "Keep a checked canonical copy of every artifact dependency "
                "before releasing this workspace.");
          const auto metadata = Version(sha);
          for (const auto &reference : metadata.at("dependencies"))
            canonical_tree(reference.at("sha256"), depth + 1);
        };
    while (selected.StepRow()) {
      const auto copy = Json::parse(ToColumnText(selected.raw(), 2));
      if (!PathReferences(copy.at("path"), root))
        continue;
      const auto sha = ToColumnText(selected.raw(), 1);
      canonical_tree(sha, 0);
      Json item = {{"id", ToColumnText(selected.raw(), 0)},
                   {"sha256", sha},
                   {"path", copy.at("path")},
                   {"manifest_sha256", copy.at("manifest_sha256")}};
      // Other plans keep their format. A new id can start automatic cleanup.
      if (!operator_release.is_null())
        item["manifest_path"] = copy.value("manifest_path", std::string{});
      copies.push_back(item);
    }
    std::optional<HostAssignment> original;
    for (const auto &assignment : store_.LoadHostAssignments(
             job->node_name, std::nullopt, "training:" + job_id))
      if (assignment.assignment_type == "model-training-run" &&
          (!original || original->id < assignment.id))
        original = assignment;
    if (!original || original->status != (job->status == "failed"
                                              ? HostAssignmentStatus::Failed
                                              : HostAssignmentStatus::Applied))
      throw std::invalid_argument(
          "Keep the completed original worker receipt.");
    const auto report = Json::parse(original->progress_json).at("report");
    if (disposable && (original->id != receipt->id ||
                       !(kind == "not_started"
                             ? naim::ReportsNoExecutorStart(report)
                             : DisposableExecutorWork(store_, *job, report))))
      throw std::invalid_argument(
          "Reload the changed worker receipt before release.");
    const auto publication =
        report.value("storage_publication", Json::object());
    const auto storage_node = config.at("storage_publication").at("node_name");
    if (disposable) {
      if (!copies.empty())
        throw std::invalid_argument(
            "Keep registered results from this preparation.");
      // No learned weights were produced. Retain every checked source, and let
      // the release worker publish the failed receipt and logs before deletion.
      std::function<void(const Json &)> retain_inputs = [&](const Json &input) {
        if (input.is_array()) {
          for (const auto &item : input)
            retain_inputs(item);
        } else if (input.is_object() && input.contains("sha256")) {
          canonical_tree(input.at("sha256"), 0);
        }
      };
      const auto inputs = config.value("executor_inputs", Json::object());
      if (inputs.empty())
        throw std::invalid_argument("Keep the checked materialization inputs.");
      for (const auto &input : inputs)
        retain_inputs(input);
      if (checked.empty())
        throw std::invalid_argument(
            "Keep a checked canonical input source.");
    } else if (publication.empty()) {
      // RegisterJob checked these unchanged selected inputs against their
      // canonical publications. Keep the original receipt; the release worker
      // verifies canonical bytes and publishes the retained records before
      // deletion, as it does for newly published results.
      const auto outputs = report.value("outputs", Json::object());
      const auto replicas =
          report.value("materialized_replicas", Json::array());
      const bool declared =
          std::all_of(copies.begin(), copies.end(), [&](const Json &copy) {
            const auto matches = [&](const Json &output) {
              return output.value("sha256", Json()) == copy.at("sha256") &&
                     output.value("path", Json()) == copy.at("path") &&
                     output.value("manifest_sha256", Json()) ==
                         copy.at("manifest_sha256");
            };
            return std::any_of(outputs.begin(), outputs.end(), matches) ||
                   std::any_of(replicas.begin(), replicas.end(), matches);
          });
      if (job->status != "completed" || copies.empty() || !declared)
        throw std::invalid_argument("Verify workspace results before release.");
    } else {
      if (publication.at("status") != "verified" ||
          publication.at("type") != "files-v2" ||
          publication.at("node_name") != storage_node)
        throw std::invalid_argument("Verify workspace results before release.");
      Digest(publication.at("report_sha256"));
      Relative(publication.at("report_relative_path"));
    }
    Json plan = {
        {"job_id", job_id},
        {"run_id", run_id},
        {"node_name", job->node_name},
        {"output_root", root.string()},
        {"source_assignment_id", original->id},
        {"storage_node_name", storage_node},
        {"records_relative_root",
         "training/workspace-records/" + run_id + "/" + job_id},
        {"copies", copies},
        {"source_report_sha256", naim::ComputeSha256Hex(report.dump())}};
    if (!operator_release.is_null())
      plan["operator_release"] = operator_release;
    plan["release_key"] = naim::TrainingWorkspaceReleaseKey(plan);
    if (preview) {
      Exec(db_.get(), "COMMIT");
      return plan;
    }
    Statement save(db_.get(), "INSERT INTO training_workspace_releases "
                              "VALUES(?1,?2,NULL,'retiring',?3)");
    save.BindText(1, job_id);
    save.BindText(2, plan.dump());
    save.BindInt64(3, Now());
    save.StepDone();
    for (const auto &copy : copies) {
      Statement retire(db_.get(),
                       "UPDATE training_artifact_replicas "
                       "SET state='retiring' WHERE id=?1 AND state='ready'");
      retire.BindText(1, copy.at("id"));
      retire.StepDone();
    }
    check_lease();
    Exec(db_.get(), "COMMIT");
    return plan;
  } catch (...) {
    sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}

void TrainingArtifacts::ConfirmWorkspaceRelease(const std::string &job_id,
                                                const Json &receipt,
                                                int assignment_id) {
  Exec(db_.get(), "BEGIN IMMEDIATE");
  try {
    Statement query(db_.get(),
                    "SELECT plan_json FROM training_workspace_releases "
                    "WHERE job_id=?1");
    query.BindText(1, job_id);
    if (!query.StepRow())
      throw std::invalid_argument(
          "The workspace has no recorded release plan.");
    const auto plan = Json::parse(ToColumnText(query.raw(), 0));
    const auto assignment = store_.LoadHostAssignment(assignment_id);
    const auto progress =
        assignment ? Json::parse(assignment->progress_json, nullptr, false)
                   : Json(nullptr);
    const bool confirmed =
        assignment &&
        assignment->node_name == plan.at("node_name").get<std::string>() &&
        assignment->assignment_type == "model-training-workspace-release" &&
        assignment->status == HostAssignmentStatus::Applied &&
        progress.is_object() &&
        progress.value("workspace_release", Json(nullptr)) == receipt &&
        Json::parse(assignment->desired_state_json).at("plan") == plan;
    const auto records = receipt.at("records_publication");
    if (!confirmed || receipt.at("release_key") != plan.at("release_key") ||
        receipt.at("job_id") != job_id || receipt.at("released") != true ||
        records.at("status") != "verified" ||
        records.at("node_name") != plan.at("storage_node_name") ||
        records.at("manifest_relative_path") !=
            plan.at("records_relative_root").get<std::string>() +
                "/workspace-records.json")
      throw std::invalid_argument(
          "A matching completed worker release receipt is required.");
    Digest(records.at("manifest_sha256"));
    for (const auto &copy : plan.at("copies")) {
      Statement mark(db_.get(),
                     "UPDATE training_artifact_replicas SET state='released' "
                     "WHERE id=?1 AND state='retiring'");
      mark.BindText(1, copy.at("id"));
      mark.StepDone();
    }
    Statement finish(db_.get(),
                     "UPDATE training_workspace_releases SET state='released',"
                     "receipt_json=?2,updated_at_ms=?3 WHERE job_id=?1");
    finish.BindText(1, job_id);
    finish.BindText(2, receipt.dump());
    finish.BindInt64(3, Now());
    finish.StepDone();
    Exec(db_.get(), "COMMIT");
  } catch (...) {
    sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}

void TrainingArtifacts::RegisterControllerInputs(int assignment_id) {
  const auto assignment = store_.LoadHostAssignment(assignment_id);
  if (!assignment || assignment->assignment_type != "controller-check-inputs" ||
      assignment->status != HostAssignmentStatus::Applied)
    throw std::invalid_argument(
        "Complete the checked input copy before registration.");
  const auto payload = Json::parse(assignment->desired_state_json);
  const auto receipt =
      Json::parse(assignment->progress_json).at("controller_inputs");
  if (receipt.at("assignment_id") != assignment_id ||
      receipt.at("source_controller") != payload.at("source_controller") ||
      receipt.at("spec_sha256") != payload.at("spec_sha256"))
    throw std::invalid_argument(
        "The input copy receipt belongs to different work.");
  const auto output =
      std::filesystem::path(payload.at("output_root").get<std::string>());
  const auto &artifacts = payload.at("sources").at("artifacts");
  const auto &copies = receipt.at("copies");
  if (!copies.is_object() || copies.size() != artifacts.size())
    throw std::invalid_argument("The input copy receipt is incomplete.");
  Exec(db_.get(), "BEGIN IMMEDIATE");
  try {
    for (const auto &[sha, descriptor] : artifacts.items()) {
      Digest(sha);
      const auto copy = copies.at(sha);
      const auto root = output / "inputs" / sha;
      const auto manifest = root / "checked-manifest.json";
      const auto kind = descriptor.at("storage_publication").at("payload_kind");
      const auto name =
          std::filesystem::path(descriptor.at("storage_publication")
                                    .at("payload_relative_path")
                                    .get<std::string>())
              .filename();
      const auto path =
          kind == "file" ? root / "payload" / name : root / "payload";
      if (copy.at("node_name") != assignment->node_name ||
          copy.at("path") != path.string() || copy.at("path_kind") != kind ||
          copy.at("manifest_path") != manifest.string() ||
          copy.at("manifest_sha256") != descriptor.at("manifest_sha256"))
        throw std::invalid_argument(
            "The worker input copy differs from its selected content.");
      const bool revived = ReviveRemovedArtifact(db_.get(), sha, assignment_id);
      const auto metadata = Metadata(descriptor);
      References(metadata.at("dependencies"));
      Statement version(db_.get(),
                        "INSERT OR IGNORE INTO training_artifact_versions "
                        "VALUES(?1,?2,?3,?4)");
      version.BindText(1, sha);
      version.BindText(2, "Controller check input");
      version.BindText(3, metadata.dump());
      version.BindInt64(4, Now());
      version.StepDone();
      if (Version(sha) != metadata)
        throw std::invalid_argument(
            "The input version has conflicting immutable metadata.");
      auto location = copy;
      location["storage_publication"] = descriptor.at("storage_publication");
      location["source_controller"] = payload.at("source_controller");
      location["copy_role"] = "prepared";
      const auto bytes = location.dump();
      Statement replica(
          db_.get(),
          "INSERT OR IGNORE INTO training_artifact_replicas "
          "VALUES(?1,?2,?3,?4,?5,'ready') ON CONFLICT(id) DO UPDATE "
          "SET state='ready',verified_at_ms=excluded.verified_at_ms "
          "WHERE training_artifact_replicas.state='released' AND ?6=1");
      replica.BindText(1, naim::ComputeSha256Hex(sha + "\n" + bytes));
      replica.BindText(2, sha);
      replica.BindText(3, assignment->node_name);
      replica.BindText(4, bytes);
      replica.BindInt64(5, Now());
      replica.BindInt(6, revived ? 1 : 0);
      replica.StepDone();
    }
    Exec(db_.get(), "COMMIT");
  } catch (...) {
    Exec(db_.get(), "ROLLBACK");
    throw;
  }
}

Json TrainingArtifacts::Resolve(const std::string &sha, const std::string &node,
                                bool local) {
  std::set<std::string> ancestors;
  std::size_t count = 0;
  return ResolveTree(sha, node, local, ancestors, count);
}

Json TrainingArtifacts::ResolveTree(const std::string &sha,
                                    const std::string &node, bool local,
                                    std::set<std::string> &ancestors,
                                    std::size_t &count) {
  if (ancestors.size() >= 32 || ++count > 4096 || !ancestors.insert(sha).second)
    throw std::invalid_argument(
        "The artifact dependency graph is cyclic or too large.");
  Statement tombstone(
      db_.get(), "SELECT 1 FROM training_artifact_tombstones WHERE sha256=?1");
  tombstone.BindText(1, sha);
  if (tombstone.StepRow())
    throw std::invalid_argument(
        "This artifact version is being removed or was removed. Publish a new "
        "checked copy before reuse.");
  auto value = Version(sha);
  Statement q(
      db_.get(),
      "SELECT replica_json FROM training_artifact_replicas WHERE sha256=?1 "
      "AND state='ready' AND (?3=0 OR node_name=?2) ORDER BY (node_name=?2) "
      "DESC,verified_at_ms DESC,id LIMIT 1");
  q.BindText(1, sha);
  q.BindText(2, node);
  q.BindInt(3, local);
  if (!q.StepRow())
    throw std::invalid_argument(
        local ? "Prepare this artifact and all dependencies on the GPU node "
                "before computation."
              : "The artifact has no checked available copy.");
  value.update(Json::parse(ToColumnText(q.raw(), 0)));
  value["dependency_bindings"] = Json::object();
  for (const auto &reference : value.at("dependencies")) {
    auto child =
        ResolveTree(reference.at("sha256"), node, local, ancestors, count);
    if (child.at("kind") != reference.at("kind") ||
        child.at("format") != reference.at("format"))
      throw std::invalid_argument("The resolved artifact dependency differs "
                                  "from its immutable identity.");
    value["dependency_bindings"][reference.at("key")] = std::move(child);
  }
  ancestors.erase(sha);
  return value;
}

Json TrainingArtifacts::ReadyReplicas(const std::string &sha256) {
  Json replicas = Json::array();
  Statement query(db_.get(),
      "SELECT replica_json FROM training_artifact_replicas "
      "WHERE sha256=?1 AND state='ready' AND NOT EXISTS "
      "(SELECT 1 FROM training_artifact_tombstones WHERE sha256=?1)");
  query.BindText(1, sha256);
  while (query.StepRow())
    replicas.push_back(Json::parse(ToColumnText(query.raw(), 0)));
  return replicas;
}

std::vector<int> TrainingArtifacts::DatasetReceiptAssignments(
    const std::string &storage_node, const Json &references) {
  Statement query(db_.get(), R"(
    SELECT DISTINCT a.id
      FROM host_assignments AS a, json_each(?2) AS ref
     WHERE a.node_name=?1 AND a.status='applied' AND a.assignment_type='model-training-run'
       AND CASE WHEN json_valid(a.progress_json) THEN (
         json_extract(a.progress_json, '$.report.dataset_artifact.archive_path') =
             json_extract(ref.value, '$.archive_path')
         AND json_extract(a.progress_json, '$.report.dataset_artifact.archive_sha256') =
             json_extract(ref.value, '$.archive_sha256')
       ) END
  )");
  query.BindText(1, storage_node);
  query.BindText(2, references.dump());
  std::vector<int> assignments;
  while (query.StepRow())
    assignments.push_back(sqlite3_column_int(query.raw(), 0));
  return assignments;
}

Json TrainingArtifacts::List() {
  Json items = Json::array();
  Statement versions(
      db_.get(),
      "SELECT sha256,name,metadata_json,created_at_ms FROM "
      "training_artifact_versions ORDER BY created_at_ms DESC,sha256");
  while (versions.StepRow()) {
    auto value = Json::parse(ToColumnText(versions.raw(), 2));
    const auto sha = ToColumnText(versions.raw(), 0);
    value["id"] = "artifact-" + sha;
    value["name"] = ToColumnText(versions.raw(), 1);
    value["created_at_ms"] = sqlite3_column_int64(versions.raw(), 3);
    value["replicas"] = Json::array();
    Statement copies(db_.get(),
                     "SELECT replica_json,verified_at_ms,state FROM "
                     "training_artifact_replicas WHERE sha256=?1 "
                     "ORDER BY (state='ready') DESC,verified_at_ms DESC,id");
    copies.BindText(1, sha);
    while (copies.StepRow()) {
      auto copy = Json::parse(ToColumnText(copies.raw(), 0));
      copy["verified_at_ms"] = sqlite3_column_int64(copies.raw(), 1);
      copy["state"] = ToColumnText(copies.raw(), 2);
      value["replicas"].push_back(std::move(copy));
    }
    if (!value["replicas"].empty()) {
      value["node_name"] = value["replicas"][0].at("node_name");
      value["storage_node"] =
          value["replicas"][0].at("storage_publication").at("node_name");
    }
    Statement tombstone(
        db_.get(),
        "SELECT state FROM training_artifact_tombstones WHERE sha256=?1");
    tombstone.BindText(1, sha);
    value["lifecycle"] = "available";
    value["available"] = std::any_of(
        value["replicas"].begin(), value["replicas"].end(),
        [](const Json &copy) { return copy.at("state") == "ready"; });
    if (tombstone.StepRow()) {
      value["lifecycle"] = ToColumnText(tombstone.raw(), 0) == "released"
                               ? "deleted"
                               : "deleting";
      value["available"] = false;
    }
    items.push_back(std::move(value));
  }
  return items;
}
} // namespace naim::controller
