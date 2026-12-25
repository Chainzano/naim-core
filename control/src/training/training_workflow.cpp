#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_access.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_lora_pair.h"
#include "naim/control/training/training_placement.h"
#include "naim/control/training/training_controller_checks.h"
#include "naim/control/training/training_credentials.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_model_acceptance.h"
#include "naim/control/training/training_model_report.h"
#include "naim/control/training/training_native_artifacts.h"
#include "naim/control/training/training_ownership.h"
#include "naim/control/training/training_recovery.h"
#include "naim/control/training/training_report_reuse.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_storage_lifecycle.h"
#include "naim/control/training/training_workflow_catalog.h"
#include "naim/control/training/training_workflow_templates.h"
#include "naim/runtime/runtime_status.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sqlite3.h>
#include <stdexcept>
#include <vector>

namespace naim::controller {
using Json = nlohmann::json;
namespace {
using Statement = naim::SqliteStatement;
std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
std::string Text(sqlite3_stmt *q, int c) {
  const auto *p = sqlite3_column_text(q, c);
  return p ? reinterpret_cast<const char *>(p) : "";
}
std::string Id() {
  std::random_device r;
  return std::to_string(Now()) + "-" + std::to_string(r());
}
bool ValidId(const std::string &id) {
  return !id.empty() && id.size() <= 64 &&
         std::all_of(id.begin(), id.end(), [](unsigned char c) {
           return std::isalnum(c) || c == '-' || c == '_';
         });
}
bool Active(const std::string &s) {
  return s == "queued" || s == "running" || s == "stopping";
}
std::vector<ModelTrainingJobRecord> ActiveTrainingJobs(ControllerStore &store) {
  std::vector<ModelTrainingJobRecord> jobs;
  std::set<std::string> seen;
  for (const std::string state : {"queued", "running", "stopping"})
    for (auto &job : store.LoadModelTrainingJobs(state))
      if (seen.insert(job.id).second)
        jobs.push_back(std::move(job));
  return jobs;
}
void RenewPendingReservations(
    ControllerStore &store, TrainingBudgetLedger &ledger,
    const std::vector<ModelTrainingRunRecord> &records) {
  const auto now = Now() * 1000;
  for (const auto &record : records) {
    const auto run = Json::parse(record.payload_json);
    if (!run.contains("graph") || run.value("hidden", false) ||
        run.value("workflow_finished", false) ||
        run.value("control", std::string{}) != "running")
      continue;
    for (const auto &stage : run.at("stages")) {
      if (stage.at("job_ids").empty())
        continue;
      const auto job = store.LoadModelTrainingJob(stage.at("job_ids").back());
      if (!job || (job->status != "queued" && job->status != "running"))
        continue;
      const auto config = Json::parse(job->training_config_json);
      if (!config.contains("gpu_lease_id") ||
          config.contains("controller_budget_source"))
        continue;
      if (run.contains("mcp_key_id") &&
          !McpKeys(store.db_path()).CanTrainRun(record.id))
        continue;
      const auto renew = [&](const std::string &node, const Json &lease_id) {
        const auto lease = ledger.Lease(lease_id);
        const auto deadline = lease.at("start_before_ms").get<std::int64_t>();
        if (lease.at("state") != "queued" || deadline <= now ||
            deadline > now + 60000 || lease.at("run_id") != record.id ||
            lease.at("budget_id") != run.at("experiment_budget_id"))
          return;
        const auto assignment = LatestTrainingAssignment(store, node, job->id);
        if (!assignment || assignment->status != HostAssignmentStatus::Pending ||
            (lease.at("assignment_id") != 0 &&
             lease.at("assignment_id") != assignment->id))
          return;
        const auto payload = Json::parse(assignment->desired_state_json);
        if (payload.value("job_id", Json()) == job->id &&
            payload.value("training_config", Json::object())
                    .value("gpu_lease_id", Json()) == lease_id)
          ledger.RenewQueued(lease_id, assignment->id, node, job->id);
      };
      if (const auto placement = ReadTrainingPlacement(config)) {
        const auto &leases = config.at("training_group_lease_ids");
        for (std::size_t index = 0; index < placement->workers.size(); ++index)
          renew(placement->workers[index].node_name, leases.at(index));
        continue;
      }
      if (job->status == "queued")
        renew(job->node_name, config.at("gpu_lease_id"));
      if (config.contains("lora_peer_gpu_lease_id"))
        renew(LoraPeer(config), config.at("lora_peer_gpu_lease_id"));
    }
  }
}
bool ClosedUnstartedReservation(TrainingBudgetLedger &ledger, const Json &run,
                                const Json &job,
                                const HostAssignment &assignment) {
  const auto config = job.at("training_config");
  if (assignment.status != HostAssignmentStatus::Pending ||
      assignment.attempt_count != 0 || !config.contains("gpu_lease_id") ||
      config.contains("controller_budget_source"))
    return false;
  const auto lease = ledger.Lease(config.at("gpu_lease_id"));
  return (lease.at("state") == "expired" || lease.at("state") == "cancelled") &&
         lease.at("assignment_id") == 0 && lease.at("deadline_ms") == 0 &&
         lease.at("observed_gpu_ms") == 0 && lease.at("charged_gpu_ms") == 0 &&
         lease.at("run_id") == run.at("id") &&
         lease.at("budget_id") == run.at("experiment_budget_id") &&
         lease.at("job_id") == job.at("id") &&
         lease.at("node_name") == job.at("node_name");
}
Json StorageCapacityWait(ControllerStore &store, const Json &job,
                         const std::vector<ModelTrainingJobRecord> &active_jobs) {
  const auto required =
      job.at("training_config").value("min_free_disk_bytes", std::uint64_t{0}) +
      job.at("training_config").value("storage_input_bytes", std::uint64_t{0});
  if (!required)
    return Json::object();
  const auto node = job.at("node_name").get<std::string>();
  const auto host = store.LoadRegisteredHost(node);
  const auto observation = store.LoadHostObservation(node);
  const auto unknown = [&]() {
    return Json{{"node_name", node}, {"required_bytes", required},
                {"type", "storage_telemetry"},
                {"message", "Waiting for storage telemetry on " + node +
                                ": a current free-space measurement is required."}};
  };
  // The worker still checks its actual output filesystem.
  if (!host || !observation)
    return unknown();
  const auto age = ControllerTimeSupport::HeartbeatAgeSeconds(observation->heartbeat_at);
  if (!age || *age > 120 || *age < -30 || host->session_state != "connected")
    return unknown();
  const auto capabilities = Json::parse(host->capabilities_json);
  const auto root = capabilities.value("storage_root", std::string{});
  const auto disks =
      Json::parse(observation->disk_telemetry_json, nullptr, false);
  if (root.empty() || !disks.is_object() || !disks.contains("items") ||
      !disks.at("items").is_array())
    return unknown();
  std::uint64_t reserved = 0;
  std::set<std::string> present;
  for (const auto &sha : disks.value("training_cache", Json::object())
                             .value("available_versions", Json::array()))
    if (sha.is_string())
      present.insert(sha);
  for (const auto &active : active_jobs) {
    if (active.id == job.at("id").get<std::string>() || active.node_name != node || !Active(active.status))
      continue;
    const auto config = Json::parse(active.training_config_json);
    reserved += TrainingStorageReservation(config, present);
  }
  for (const auto &disk : disks.at("items")) {
    if (!disk.is_object() ||
        disk.value("disk_name", std::string{}) != "storage-root" ||
        disk.value("mount_point", std::string{}) != root ||
        !disk.contains("free_bytes") ||
        !disk.at("free_bytes").is_number_unsigned())
      continue;
    const auto available = disk.at("free_bytes").get<std::uint64_t>();
    const auto policy = TrainingStoragePolicy(store, node);
    const auto safety = std::max(
        static_cast<std::uint64_t>(policy.at("reserve_gib").get<double>() *
                                   1024 * 1024 * 1024),
        static_cast<std::uint64_t>(disk.value("total_bytes", std::uint64_t{0}) *
                                   policy.at("reserve_percent").get<double>() /
                                   100));
    const auto needed =
        TrainingStorageReservation(job.at("training_config"), present) + safety;
    if (available >= reserved && available - reserved >= needed)
      return Json::object();
    return {
        {"node_name", node},
        {"available_bytes", available},
        {"required_bytes", needed},
        {"safety_reserve_bytes", safety},
        {"keep_versions", job.at("training_config")
                              .value("storage_input_versions", Json::array())},
        {"reserved_bytes", reserved},
        {"message",
         "Waiting for storage on " + node + ": " +
             std::to_string(available / (1024 * 1024)) + " MiB available; " +
             std::to_string(needed / (1024 * 1024)) +
             " MiB required including safety reserve; " +
             std::to_string(reserved / (1024 * 1024)) +
             " MiB reserved for active Training work. This action will "
             "continue automatically."}};
  }
  return unknown();
}
constexpr char kReleaseSourceOwner[] =
    "Only the owner of the source Training run or an administrator can release "
    "its workspaces.";
bool FinishedReleaseSource(const Json &run) {
  const auto status = run.value("status", std::string{});
  return !run.value("has_active_stages", false) &&
         (status == "completed" || status == "failed" || status == "stopped");
}
struct Conflict : std::runtime_error {
  using std::runtime_error::runtime_error;
};
class WorkflowDb {
public:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
  std::string lease;
  explicit WorkflowDb(const std::string &path) {
    sqlite3 *raw = nullptr;
    if (sqlite3_open_v2(path.c_str(), &raw,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                            SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
      if (raw)
        sqlite3_close(raw);
      throw std::runtime_error("training storage unavailable");
    }
    db.reset(raw);
    sqlite3_busy_timeout(raw, 5000);
    Exec("CREATE TABLE IF NOT EXISTS training_drafts(id TEXT PRIMARY "
         "KEY,revision INTEGER NOT NULL,document TEXT NOT NULL,updated_at TEXT "
         "NOT NULL);"
         "CREATE TABLE IF NOT EXISTS training_execution_lease(id INTEGER "
         "PRIMARY KEY,owner TEXT NOT NULL,expires INTEGER NOT NULL);"
         "CREATE TABLE IF NOT EXISTS training_run_events(event_key TEXT "
         "PRIMARY KEY,created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);");
  }
  void Exec(const std::string &sql) {
    if (sqlite3_exec(db.get(), sql.c_str(), nullptr, nullptr, nullptr) !=
        SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db.get()));
  }
  ~WorkflowDb() {
    if (!lease.empty()) {
      try {
        Statement q(
            db.get(),
            "DELETE FROM training_execution_lease WHERE id=1 AND owner=?1");
        q.BindText(1, lease);
        q.StepDone();
      } catch (...) {
      }
    }
  }
  bool Acquire() {
    lease = Id();
    Statement q(
        db.get(),
        "INSERT INTO training_execution_lease VALUES(1,?1,?2) ON CONFLICT(id) "
        "DO UPDATE SET owner=excluded.owner,expires=excluded.expires WHERE "
        "expires<?3");
    q.BindText(1, lease);
    q.BindInt64(2, Now() + 60);
    q.BindInt64(3, Now());
    q.StepDone();
    if (sqlite3_changes(db.get()) != 1) {
      lease.clear();
      return false;
    }
    return true;
  }
  void Renew() {
    Statement q(db.get(), "UPDATE training_execution_lease SET expires=?2 "
                          "WHERE id=1 AND owner=?1 AND expires>=?3");
    q.BindText(1, lease);
    q.BindInt64(2, Now() + 60);
    q.BindInt64(3, Now());
    q.StepDone();
    if (sqlite3_changes(db.get()) != 1)
      throw Conflict("training execution lease expired");
  }
  Json Draft(const std::string &id) {
    Statement q(
        db.get(),
        "SELECT revision,document,updated_at FROM training_drafts WHERE id=?1");
    q.BindText(1, id);
    if (!q.StepRow())
      return nullptr;
    auto d = Json::parse(Text(q.raw(), 1));
    d["id"] = id;
    d["revision"] = sqlite3_column_int(q.raw(), 0);
    d["updated_at"] = Text(q.raw(), 2);
    return d;
  }
  Json SaveDraft(const std::string &id, const Json &d, int revision) {
    Statement q(
        db.get(),
        "INSERT INTO training_drafts(id,revision,document,updated_at) "
        "VALUES(?1,1,?2,CURRENT_TIMESTAMP) ON CONFLICT(id) DO UPDATE SET "
        "revision=revision+1,document=excluded.document,updated_at=CURRENT_"
        "TIMESTAMP WHERE revision=?3");
    q.BindText(1, id);
    q.BindText(2, d.dump());
    q.BindInt(3, revision);
    q.StepDone();
    if (sqlite3_changes(db.get()) != 1)
      throw Conflict("Draft changed. Reload it before saving.");
    return Draft(id);
  }
  bool SaveRun(const ModelTrainingRunRecord &before, const Json &after) {
    Statement q(db.get(), "UPDATE model_training_runs SET payload_json=?2 "
                          "WHERE id=?1 AND payload_json=?3");
    q.BindText(1, before.id);
    q.BindText(2, after.dump());
    q.BindText(3, before.payload_json);
    q.StepDone();
    return sqlite3_changes(db.get()) == 1;
  }
  void Event(const Json &run, const std::string &key, const std::string &type,
             const std::string &severity, const std::string &message) {
    Exec("BEGIN IMMEDIATE");
    try {
      Statement mark(
          db.get(),
          "INSERT OR IGNORE INTO training_run_events(event_key) VALUES(?1)");
      mark.BindText(1, run.at("id").get<std::string>() + ":" + key);
      mark.StepDone();
      if (sqlite3_changes(db.get()) == 1) {
        Statement q(
            db.get(),
            "INSERT INTO "
            "event_log(plane_name,node_name,worker_name,category,event_type,"
            "severity,message,payload_json,created_at) "
            "VALUES(?1,'','','training',?2,?3,?4,?5,CURRENT_TIMESTAMP)");
        q.BindText(1, run.at("id").get<std::string>());
        q.BindText(2, type);
        q.BindText(3, severity);
        q.BindText(4, run.value("output_name", std::string{}) + ": " + message);
        q.BindText(5, Json{{"run_id", run.at("id")}}.dump());
        q.StepDone();
      }
      Exec("COMMIT");
    } catch (...) {
      Exec("ROLLBACK");
      throw;
    }
  }
};
Json Definition(const std::string &type, const Json &executors = Json::array()) {
  const auto catalog = TrainingWorkflowCatalog(executors);
  for (const auto &b : catalog.at("blocks"))
    if (b.at("type") == type)
      return b;
  throw std::invalid_argument("Unknown block type: " + type);
}
Json Settings(const Json &block, const Json &executors = Json::array()) {
  Json s = Json::object();
  const auto definition = Definition(block.at("type"), executors);
  for (const auto &f : definition.at("fields"))
    s[f.at("key").get<std::string>()] = f.at("default");
  s.update(block.value("settings", Json::object()));
  if (const auto placement = ReadTrainingPlacement(s)) {
    if (definition.value("category", std::string{}) != "train")
      throw std::invalid_argument("Choose a training action for the worker group.");
    s["node_name"] = placement->workers.front().node_name;
    s["gpu_ids"] = placement->workers.front().gpu_ids;
  }
  if (definition.value("category", std::string{}) != "train")
    s.erase("max_minutes");
  return s;
}
void ApplyCompletionPolicy(const Json &definition, const Json &settings,
                           Json &config) {
  const bool training = definition.value("category", std::string{}) == "train";
  config.erase("max_runtime_seconds");
  if (training)
    config["max_runtime_seconds"] =
        settings.at("max_minutes").get<double>() * 60;
  config["completion_policy"] = training ? "training_limit" : "until_result";
}
Json PointerValue(const Json &doc, std::string key) {
  try {
    std::replace(key.begin(), key.end(), '.', '/');
    return doc.at(Json::json_pointer("/" + key));
  } catch (...) {
    return nullptr;
  }
}
Json JobReport(ControllerStore &store, const std::string &id) {
  auto job = store.LoadModelTrainingJob(id);
  if (!job)
    return nullptr;
  std::optional<HostAssignment> latest;
  for (const auto &a : store.LoadHostAssignments(job->node_name, std::nullopt,
                                                 "training:" + id))
    if (a.assignment_type == "model-training-run" &&
        (!latest || a.id > latest->id))
      latest = a;
  if (!latest)
    return Json::object();
  auto p = Json::parse(latest->progress_json, nullptr, false);
  return p.is_object() ? p.value("report", Json::object()) : Json::object();
}
std::string StorageRoot(ControllerStore &store, const std::string &name) {
  auto host = store.LoadRegisteredHost(name);
  if (!host)
    throw std::invalid_argument("Select a registered execution node.");
  auto c = Json::parse(host->capabilities_json);
  const auto root =
      c.value("storage_root", c.value("capacity_summary", Json::object())
                                  .value("storage_root", std::string{}));
  if (root.empty() || !std::filesystem::path(root).is_absolute())
    throw std::invalid_argument(
        "The execution node has no configured storage root.");
  return root;
}
std::string NodeRoot(ControllerStore &store, const std::string &name) {
  return StorageRoot(store, name) + "/training/workflows";
}
Json WorkflowOutput(ControllerStore &store, const Json &run, const Json &stage,
                    const std::string &handle) {
  const auto result = stage.value("result", Json::object());
  auto bound = result.contains("outputs")
                   ? TrainingArtifactOutput(store, stage, handle)
                   : result;
  const auto source = std::find_if(
      run.at("graph").at("nodes").begin(), run.at("graph").at("nodes").end(),
      [&](const Json &node) { return node.at("id") == stage.at("key"); });
  if (source == run.at("graph").at("nodes").end())
    throw std::invalid_argument(
        "The saved result has no source block in this run.");
  if (source->at("type") == "artifact")
    bound = TrainingArtifact(store, source->at("settings").at("artifact_id"));
  if (!bound.contains("kind")) {
    bound["kind"] =
        Definition(source->at("type"), run.value("executors", Json::array()))
            .at("output");
  }
  // Bind measurements to their checked model edge. This also recovers origin
  // context from retained reports whose worker input lost transient metadata.
  if (bound.value("kind", std::string{}) == "report" &&
      bound.contains("candidate_id")) {
    for (const auto &edge : run.at("graph").at("edges")) {
      if (edge.at("target") != stage.at("key") ||
          (edge.at("targetHandle") != "model" &&
           edge.at("targetHandle") != "candidate"))
        continue;
      const auto model_stage =
          std::find_if(run.at("stages").begin(), run.at("stages").end(),
                       [&](const Json &item) {
                         return item.at("key") == edge.at("source");
                       });
      if (model_stage == run.at("stages").end())
        throw std::invalid_argument("The measured model has no source stage.");
      const auto model =
          WorkflowOutput(store, run, *model_stage,
                         edge.value("sourceHandle", std::string("output")));
      bound = WithTrainingModelReportOrigin(std::move(bound), model);
    }
  }
  bound.erase("workflow_result_id");
  bound["workflow_run_id"] = run.at("id");
  bound["workflow_stage_id"] = stage.at("key");
  bound["workflow_output_key"] = handle;
  bound["workflow_result_id"] =
      bound.value("artifact_contract_version", Json(0)) == 2 &&
              bound.contains("path") && bound.contains("sha256")
          ? bound.at("sha256")
          : Json(naim::ComputeSha256Hex(bound.dump()));
  return bound;
}
Json Inputs(ControllerStore &store, const Json &run, const Json &block) {
  Json out = Json::object();
  const auto ports =
      Definition(block.at("type"), run.value("executors", Json::array()))
          .at("inputs");
  // The scheduler handles after edges. They do not acquire artifact inputs.
  for (const auto &e : run.at("graph").at("edges"))
    if (e.at("target") == block.at("id") && e.at("targetHandle") != "after") {
      for (const auto &stage : run.at("stages"))
        if (stage.at("key") == e.at("source")) {
          const auto key = e.at("targetHandle").get<std::string>();
          const auto port =
              std::find_if(ports.begin(), ports.end(), [&](const Json &value) {
                return value.at("key") == key;
              });
          if (port != ports.end() && port->value("allow_skipped", false) &&
              (stage.value("manual_status", "pending") == "skipped" || stage.value("branch_skipped", false)))
            continue;
          auto bound = WorkflowOutput(
              store, run, stage, e.value("sourceHandle", std::string("output")));
          if (port != ports.end() && port->value("multiple", false)) {
            if (!out.contains(key))
              out[key] = Json::array();
            if (out[key].size() >= 256)
              throw std::invalid_argument(
                  "An input can contain at most 256 artifacts.");
            out[key].push_back(std::move(bound));
          } else
            out[key] = std::move(bound);
        }
    }
  return out;
}
Json ArtifactDataset(const Json &report) {
  if (!report.contains("dataset_artifact") ||
      !report.value("inspection", Json::object()).value("valid", false))
    throw std::invalid_argument(
        "The selected dataset has no verified version.");
  return report;
}
bool CompletedModelOutput(const std::string &status, const Json &report) {
  return status == "completed" ||
      (status == "stopped" && report.value("stop_reason", std::string{}) == "time_limit" &&
       report.value("storage_publication", Json::object()).value("status", std::string{}) == "verified");
}
std::optional<Json> NativePackageResource(ControllerStore &store,
                                          const ModelTrainingJobRecord &job,
                                          const Json &report) {
  try {
    Json parameters = {{"source_job_id", job.id}, {"member_root", ""}};
    std::string node;
    if (report.value("artifact_type", std::string{}) == "asr") {
      const auto publication = report.at("storage_publication");
      if (publication.value("status", std::string{}) != "verified")
        return std::nullopt;
      node = publication.at("node_name");
      const auto relative = std::filesystem::path(
          publication.at("relative_path").get<std::string>());
      if (relative.is_absolute())
        return std::nullopt;
      parameters["archive_path"] =
          (std::filesystem::path(StorageRoot(store, node)) / relative).string();
      parameters["archive_sha256"] = publication.at("archive_sha256");
      const auto output = std::filesystem::path(job.output_root);
      const auto model =
          std::filesystem::path(report.at("artifact_path").get<std::string>());
      if (!output.is_absolute() || !model.is_absolute())
        return std::nullopt;
      parameters["member_root"] =
          model.lexically_relative(output).generic_string();
      parameters["artifact_kind"] = "model";
      parameters["artifact_format"] = "gemma-audio-reader-v1";
      parameters["family"] = "stt";
    } else if (job.method == "dataset_prepare" &&
               report.contains("dataset_artifact") &&
               report.value("inspection", Json::object())
                   .value("valid", false) &&
               report.value("dataset_sources", Json::array()).empty()) {
      const auto type = report.value("artifact_type", std::string{});
      if (type != "speech_dataset" && type != "text_dataset")
        return std::nullopt;
      const auto reference = report.at("dataset_artifact");
      node = reference.at("storage_node_name");
      if (node != job.node_name)
        return std::nullopt;
      parameters["archive_path"] = reference.at("archive_path");
      parameters["archive_sha256"] = reference.at("archive_sha256");
      parameters["dataset_manifest_sha256"] = reference.at("manifest_sha256");
      parameters["artifact_kind"] = "dataset";
      parameters["artifact_format"] = type == "speech_dataset"
                                          ? "naim-speech-dataset-v1"
                                          : "naim-text-dataset-v1";
    } else
      return std::nullopt;
    const auto host = store.LoadRegisteredHost(node);
    if (!host || host->registration_state != "registered" ||
        (!host->storage_role_enabled && host->derived_role != "storage"))
      return std::nullopt;
    const auto root = std::filesystem::path(StorageRoot(store, node));
    const auto path =
        std::filesystem::path(parameters.at("archive_path").get<std::string>());
    const auto relative = path.lexically_relative(root);
    if (!path.is_absolute() || relative.empty() || relative == "." ||
        (parameters.at("member_root").get<std::string>().empty() &&
         parameters.at("artifact_kind") == "model"))
      return std::nullopt;
    for (const auto &candidate :
         {relative, std::filesystem::path(
                        parameters.at("member_root").get<std::string>())}) {
      if (candidate.is_absolute())
        return std::nullopt;
      for (const auto &part : candidate)
        if (part == "..")
          return std::nullopt;
    }
    for (const auto *key : {"archive_sha256", "dataset_manifest_sha256"}) {
      if (!parameters.contains(key))
        continue;
      const auto digest = parameters.at(key).get<std::string>();
      if (digest.size() != 64 ||
          !std::all_of(digest.begin(), digest.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
          }))
        return std::nullopt;
    }
    return Json{{"id", "native:" + job.id},
                {"name", job.output_name},
                {"kind", parameters.at("artifact_kind")},
                {"format", parameters.at("artifact_format")},
                {"node_name", node},
                {"connected", host->session_state == "connected"},
                {"parameters", parameters}};
  } catch (const std::exception &) {
    return std::nullopt;
  }
}
Json SavedCheckpointSteps(const std::string &output_root, const Json &report) {
  Json steps = Json::array();
  const auto root = std::filesystem::path(output_root).lexically_normal();
  if (!root.is_absolute())
    return steps;
  for (const auto &entry : report.value("checkpoints", Json::array())) {
    if (!entry.is_object() || !entry.value("resumable", false) ||
        !entry.contains("path") || !entry.at("path").is_string())
      continue;
    const auto path = std::filesystem::path(entry.at("path").get<std::string>()).lexically_normal();
    const auto name = path.filename().string();
    if (path.parent_path() != root || !name.starts_with("checkpoint-"))
      continue;
    const auto number = name.substr(11);
    if (number.empty() || !std::all_of(number.begin(), number.end(), [](unsigned char c) { return std::isdigit(c); }))
      continue;
    try {
      const auto step = std::stoll(number);
      if (step > 0)
        steps.push_back({{"step", step}, {"path", path.string()}});
    } catch (const std::exception &) {
      continue;
    }
  }
  return steps;
}
Json ControllerCheckInputReferences(const Json &value, std::size_t depth = 0) {
  if (depth >= 32) throw std::invalid_argument("The check input tree is too deep.");
  if (value.is_object() && value.contains("artifact_contract_version"))
    return {{"artifact_contract_version", 2}, {"sha256", value.at("sha256")},
            {"kind", value.at("kind")}, {"format", value.at("format")}};
  auto selected = value;
  if (selected.is_array() || selected.is_object())
    for (auto &child : selected) child = ControllerCheckInputReferences(child, depth + 1);
  return selected;
}

Json MakeJob(ControllerStore &store, const Json &run, const Json &block,
             const Json &input, const std::string &id) {
  const auto type = block.at("type").get<std::string>();
  const auto stage_executors = TrainingStageExecutors(run, block.at("id"));
  auto s = Settings(block, stage_executors);
  const auto node = s.value("node_name", std::string{});
  const auto root = NodeRoot(store, node);
  Json config = block.value("advanced", Json::object());
  config.update(s);
  const auto definition = Definition(type, stage_executors);
  if (input.contains("parameters") && std::any_of(definition.at("inputs").begin(), definition.at("inputs").end(), [](const Json &port) { return port.at("key") == "parameters" && port.at("type") == "parameters"; })) {
    const auto values = input.at("parameters").at("parameters");
    for (auto value = values.begin(); value != values.end(); ++value) {
      const auto field = std::find_if(
          definition.at("fields").begin(), definition.at("fields").end(),
          [&](const Json &item) { return item.at("key") == value.key(); });
      if (field == definition.at("fields").end() ||
          value.key() == "max_minutes" ||
          (field->at("type") != "number" && field->at("type") != "boolean"))
        throw std::invalid_argument("Search can only change declared numeric "
                                    "or boolean training fields.");
      if (field->at("type") == "number") {
        if (!value.value().is_number() ||
            !std::isfinite(value.value().get<double>()) ||
            (field->contains("min") && value.value() < field->at("min")) ||
            (field->contains("max") && value.value() > field->at("max")))
          throw std::invalid_argument(
              "The suggested value is outside the training field limits: " +
              value.key());
      } else if (!value.value().is_boolean())
        throw std::invalid_argument(
            "The suggested training switch must be true or false.");
      config[value.key()] = value.value();
    }
  }
  for (const auto *k : {"node_name", "max_minutes", "method"})
    config.erase(k);
  if (run.contains("training_image") && LoraPeer(config).empty() &&
      !ReadTrainingPlacement(config))
    config["training_image"] = run.at("training_image");
  Json job{
      {"id", id},
      {"node_name", node},
      {"output_name",
       block.value(
           "label",
           Definition(type, stage_executors).at("label").get<std::string>())},
      {"output_root", root + "/" + run.at("id").get<std::string>() + "/" + id},
      {"training_config", config}};
  if (type.starts_with("runtime.")) {
    const auto binding = TrainingExecutorOperation(stage_executors, type);
    const auto &executor = binding.at("executor");
    const auto &operation = binding.at("operation");
    auto parameters = s.at("parameters");
    for (const auto &port : operation.at("inputs"))
      if (port.at("key") == "parameters" && port.at("type") == "parameters" && input.contains("parameters"))
        parameters.update(input.at("parameters").at("parameters"));
    auto runtime_inputs = input;
    const auto recovery_stage = std::find_if(run.at("stages").begin(), run.at("stages").end(),
        [&](const Json &stage) { return stage.at("key") == block.at("id"); });
    if (recovery_stage != run.at("stages").end() && recovery_stage->contains("recovery_input")) {
      const auto &selection = recovery_stage->at("recovery_input");
      const auto mode = selection.at("mode").get<std::string>();
      if (mode == "full_state" && ReadTrainingPlacement(s))
        throw std::invalid_argument("Group continuation requires a checked executor checkpoint for each rank.");
      if (mode == "full_state") {
        parameters = selection.at("parameters");
        runtime_inputs = selection.at("inputs");
      }
      Json recovery_config = {{"executor_manifest", executor},
          {"executor_operation", operation.at("id")},
          {"executor_parameters", TrainingExecutorParameters(operation, parameters)},
          {"executor_inputs", runtime_inputs}, {"gpu_ids", s.value("gpu_ids", Json::array())}};
      const auto artifact = ResolveTrainingRecoveryInput(store, *recovery_stage,
          recovery_config, node, mode, selection.at("version"));
      const auto port = TrainingRecoveryPort(recovery_config, artifact, mode);
      if (mode == "weights_only")
        for (const auto &candidate : operation.at("inputs"))
          if (candidate.at("type") == "checkpoint")
            runtime_inputs.erase(candidate.at("key").get<std::string>());
      runtime_inputs[port] = artifact;
    }
    const bool gpu = operation.at("resources").at("gpu");
    config = {{"executor_manifest", executor}, {"executor_operation", operation.at("id")},
              {"executor_parameters", TrainingExecutorParameters(operation, parameters)},
              {"executor_inputs", runtime_inputs},
              {"gpu_ids", gpu ? s.value("gpu_ids", Json::array()) : Json::array()},
              {"training_image", executor.at("image")},
              {"min_free_disk_bytes", operation.at("resources").at("min_disk_mb").get<std::uint64_t>() * 1024 * 1024},
              {"min_free_gpu_mib", operation.at("resources").at("min_gpu_memory_mb")},
              {"min_free_host_mib", operation.at("resources").at("min_host_memory_mb")},
              {"gpu_budget_hours", run.at("budget").at("limit_hours")},
              {"gpu_budget_path", root + "/" + run.at("id").get<std::string>() + "/accounting/gpu-budget.jsonl"}};
    config["min_free_disk_bytes"] = std::max(
        config.at("min_free_disk_bytes").get<std::uint64_t>(),
        static_cast<std::uint64_t>(std::ceil(s.value("workspace_disk_gib", 0.0) * 1024 * 1024 * 1024)));
    if (const auto placement = ReadTrainingPlacement(s)) {
      if (!gpu || !operation.at("resources").value("training_group", false))
        throw std::invalid_argument("Select a GPU executor that supports the selected group mode.");
      config["training_placement"] = s.at("training_placement");
    } else if (!operation.at("resources").value("distributed", false) &&
               config.at("gpu_ids").size() > 1)
      throw std::invalid_argument("This executor operation does not support distributed execution.");
    for (const auto &port : operation.at("inputs")) {
      const auto key = port.at("key").get<std::string>();
      if (!runtime_inputs.contains(key)) continue;
      const auto accepted = port.value("accepts", Json::array({port.at("type")}));
      const auto values = port.value("multiple", false)
                              ? runtime_inputs.at(key)
                              : Json::array({runtime_inputs.at(key)});
      if (!values.is_array() || values.size() > 256)
        throw std::invalid_argument("The artifact input list is invalid.");
      for (const auto &artifact : values)
        if (port.at("type") != "artifact" &&
            std::find(accepted.begin(), accepted.end(),
                      artifact.value("kind", Json(nullptr))) == accepted.end())
          throw std::invalid_argument(
              "The resolved artifact type does not match " + key + ".");
    }
    config["executor_mounts"] = TrainingExecutorMounts(operation, config.at("executor_parameters"),
        std::filesystem::path(root).parent_path().parent_path().string());
    auto resolved_inputs = runtime_inputs;
    config["executor_owned_inputs"] =
        operation.value("owned_input_views", false);
    PrepareTrainingExecutorInputs(store, node, job.at("output_root"), resolved_inputs, config, gpu);
    config["executor_inputs"] = resolved_inputs;
    std::set<std::string> cached_versions;
    if (const auto observed = store.LoadHostObservation(node)) {
      const auto telemetry =
          Json::parse(observed->disk_telemetry_json, nullptr, false);
      if (telemetry.is_object())
        for (const auto &sha : telemetry.value("training_cache", Json::object())
                                   .value("available_versions", Json::array()))
          if (sha.is_string())
            cached_versions.insert(sha);
    }
    std::set<std::string> input_versions;
    Json missing_inputs = Json::object();
    std::uint64_t input_bytes = 0, model_bytes = 0, checkpoint_bytes = 0,
                  missing_bytes = 0;
    std::function<void(const Json &)> measure = [&](const Json &value) {
      if (!value.is_structured())
        return;
      if (value.is_object() && value.contains("sha256") &&
          value.contains("size_bytes")) {
        if (!input_versions.insert(value.at("sha256")).second)
          return;
        const auto bytes = value.at("size_bytes").get<std::uint64_t>();
        input_bytes += bytes;
        if (value.value("kind", std::string{}) == "model")
          model_bytes += bytes;
        if (value.value("kind", std::string{}) == "checkpoint")
          checkpoint_bytes += bytes;
        if (value.contains("transfer") &&
            !value.at("transfer").value("local_source", false) &&
            !cached_versions.contains(value.at("sha256"))) {
          missing_bytes += bytes;
          missing_inputs[value.at("sha256").get<std::string>()] = bytes;
        }
        for (const auto &child :
             value.value("dependency_bindings", Json::object()))
          measure(child);
        return;
      }
      for (const auto &child : value)
        measure(child);
    };
    measure(resolved_inputs);
    const auto disk =
        operation.at("resources").value("disk_usage", Json::object());
    const auto writes = TrainingExecutorWriteEstimate(
        disk, input_bytes, model_bytes, checkpoint_bytes);
    config["min_free_disk_bytes"] =
        std::max(config.at("min_free_disk_bytes").get<std::uint64_t>(), writes);
    config["storage_input_versions"] = Json(input_versions);
    config["storage_input_bytes"] = missing_bytes;
    config["storage_missing_inputs"] = missing_inputs;
    config["storage_estimate_complete"] = disk.value("complete", false);
    const auto storage_policy = TrainingStoragePolicy(store, node);
    config["storage_reserve_bytes"] = static_cast<std::uint64_t>(
        storage_policy.at("reserve_gib").get<double>() * 1024 * 1024 * 1024);
    for (const auto &storage_node : TrainingStorageNodes(store))
      if (storage_node.at("node_name") == node)
        config["storage_reserve_bytes"] = storage_node.value(
            "reserve_bytes",
            config.at("storage_reserve_bytes").get<std::uint64_t>());
    if (recovery_stage != run.at("stages").end() && recovery_stage->contains("recovery_input"))
      config["recovery_input"] = recovery_stage->at("recovery_input");
    const auto storage = s.value("storage_node", run.value("storage_node", std::string{}));
    if (!storage.empty())
      config["storage_publication"] = {{"format", "files-v2"}, {"node_name", storage}, {"relative_root", "training/workflows/" + run.at("id").get<std::string>()}};
    job["method"] = gpu ? "executor_run" : "dataset_prepare";
    job["runner_profile"] = "naim-executor";
    job["dataset_format"] = "artifact";
    job["base_model_path"] = root;
    job["dataset_source"] = root;
    ApplyCompletionPolicy(definition, s, config);
    job["training_config"] = config;
    return job;
  }
  if (type == "checkpoint") {
    const auto source = store.LoadModelTrainingJob(s.at("source_job_id"));
    if (!source || source->method != "ctc_head" ||
        (source->status != "completed" && source->status != "stopped"))
      throw std::invalid_argument("Select a finished frozen speech reader action.");
    const auto report = JobReport(store, source->id);
    if (!report.contains("artifact_path") ||
        !report.value("frozen_parameters_unchanged", false) ||
        report.value("storage_publication", Json::object()).value("status", std::string{}) != "verified")
      throw std::invalid_argument("The source reader must have a verified published output.");
    if (source->node_name != node)
      throw std::invalid_argument("Restore the checkpoint on its source node.");
    const auto step = s.at("checkpoint_step").get<double>();
    const auto checkpoints = SavedCheckpointSteps(source->output_root, report);
    const auto found = std::find_if(checkpoints.begin(), checkpoints.end(), [&](const Json &entry) {
      return entry.at("step").get<double>() == step;
    });
    if (found == checkpoints.end())
      throw std::invalid_argument("Select a saved checkpoint from this training action.");
    const auto source_config = Json::parse(source->training_config_json);
    config["checkpoint_export"] = true;
    config["checkpoint_path"] = found->at("path").get<std::string>() + "/model.safetensors";
    config["checkpoint_source_job_id"] = source->id;
    config["checkpoint_step"] = found->at("step");
    config["encoder_base_model_path"] = source_config.value("encoder_base_model_path", Json(source->base_model_path));
    config["reader_training_config"] = source_config.value("reader_training_config", source_config);
    config["gpu_ids"] = Json::array();
    job["method"] = "dataset_prepare";
    job["runner_profile"] = "speech-data";
    job["dataset_format"] = "speech_jsonl";
    job["base_model_path"] = report.at("artifact_path");
    job["dataset_source"] = report.at("artifact_path");
  } else if (type == "place_model") {
    const auto model = input.at("model");
    const auto publication = model.value("storage_publication", Json::object());
    if (publication.value("status", std::string{}) != "verified" ||
        !publication.contains("archive_sha256"))
      throw std::invalid_argument("Publish the model with a verified archive "
                                  "before moving it to another node.");
    const auto storage = store.LoadRegisteredHost(publication.at("node_name"));
    if (!storage)
      throw std::invalid_argument("The model storage node is not registered.");
    const auto storage_root = Json::parse(storage->capabilities_json)
                                  .at("storage_root")
                                  .get<std::string>();
    config["model_artifact"] = {
        {"storage_node_name", publication.at("node_name")},
        {"archive_path",
         storage_root + "/" +
             publication.at("relative_path").get<std::string>()},
        {"archive_sha256", publication.at("archive_sha256")}};
    config["model_cache_root"] =
        root + "/model-cache/" +
        publication.at("archive_sha256").get<std::string>();
    config["workflow_model"] = model;
    config["input_preparation"] = true;
    config["gpu_ids"] = Json::array();
    job["method"] = "dataset_prepare";
    job["runner_profile"] = "speech-data";
    job["dataset_format"] = "speech_jsonl";
    job["base_model_path"] = job.at("output_root");
    job["dataset_source"] = job.at("output_root");
  } else if (type == "prepare" || type == "prepare_text" || type == "mix" ||
             type == "sample") {
    job["method"] = "dataset_prepare";
    job["runner_profile"] = "speech-data";
    job["dataset_format"] = "speech_jsonl";
    job["base_model_path"] = job["output_root"];
    job["dataset_source"] = job["output_root"];
    config["gpu_ids"] = Json::array();
    if (type == "sample") {
      const auto source = ArtifactDataset(input.at("dataset"));
      if (source.at("dataset_artifact").at("storage_node_name") != node)
        throw std::invalid_argument(
            "Sample data on its canonical storage node.");
      config["dataset_recipe"] = {
          {"type", "subset"},
          {"version", s.at("version")},
          {"max_rows_per_split", s.at("max_rows_per_split")},
          {"sources", Json::array({{{"name", "source"},
                                    {"dataset_root", source.at("dataset_path")},
                                    {"dataset_artifact",
                                     source.at("dataset_artifact")}}})}};
    } else if (type == "prepare_text") {
      config["dataset_recipe"] = {{"type", "text"},
                                  {"version", s.at("version")},
                                  {"repo_id", s.at("repository")},
                                  {"revision", s.at("revision")},
                                  {"configuration", s.at("configuration")},
                                  {"dataset_format", s.at("dataset_format")},
                                  {"text_column", s.at("text_column")},
                                  {"splits",
                                   {{"train", s.at("train_split")},
                                    {"validation", s.at("validation_split")},
                                    {"test", s.at("test_split")}}}};
    } else if (type == "prepare") {
      Json partitions = Json::array();
      for (const auto *split : {"train", "validation", "test"})
        partitions.push_back({{"split", split},
                              {"subset", s.at("subset_prefix").get<std::string>() + split},
                              {"prefix", s.at(std::string(split) + "_split")}});
      config["dataset_recipe"] = {
          {"type", "hub_speech"},
          {"version", s.at("version")},
          {"repo_id", s.at("repository")},
          {"name", s.at("version")},
          {"revision", s.at("revision")},
          {"language", s.at("language")},
          {"license",
           s.value("license", std::string("See source dataset card"))},
          {"speaker_namespace", s.at("repository")},
          {"max_train_hours", s.at("max_train_hours")},
          {"source_card_revision", s.at("source_card_revision")},
          {"sample_seed", s.at("sample_seed")},
          {"partitions", partitions},
          {"columns",
           {{"audio", s.at("audio_column")},
            {"text", s.at("text_column")},
            {"id", s.at("id_column")},
            {"speaker", s.at("speaker_column")},
            {"duration_start", s.at("duration_start_column")},
            {"duration_end", s.at("duration_end_column")}}}};
    } else {
      Json sources = Json::array();
      for (const auto &port : {"source_a", "source_b"}) {
        const auto d = ArtifactDataset(input.at(port));
        const auto ref = d.at("dataset_artifact");
        if (ref.at("storage_node_name") != node)
          throw std::invalid_argument(
              "Mixture sources must be on the selected storage node.");
        const double weight =
            s.at(std::string(port) == "source_a" ? "weight_a" : "weight_b");
        const auto leaves = d.value("dataset_sources", Json::array());
        if (!leaves.empty()) {
          double total = 0;
          for (const auto &leaf : leaves)
            total += leaf.at("sampling_weight").get<double>();
          for (auto leaf : leaves) {
            leaf["dataset_root"] = leaf.at("storage_dataset_root");
            leaf["sampling_weight"] =
                weight * leaf.at("sampling_weight").get<double>() / total;
            if (std::string(port) != "source_a")
              leaf["vocabulary"] = false;
            sources.push_back(leaf);
          }
          continue;
        }
        sources.push_back(
            {{"name", s.at(std::string(port) + "_name")},
             {"dataset_artifact", ref},
             {"dataset_root", d.at("dataset_path")},
             {"sampling_weight",
              s.at(std::string(port) == "source_a" ? "weight_a" : "weight_b")},
             {"vocabulary", std::string(port) == "source_a"}});
      }
      config["dataset_recipe"] = {{"type", "mixture"},
                                  {"version", s.at("version")},
                                  {"vocabulary_policy", s.at("vocabulary_policy")},
                                  {"vocabulary_languages", s.at("vocabulary_languages")},
                                  {"vocabulary_max_additions", s.at("vocabulary_max_additions")},
                                  {"sources", sources}};
    }
  } else {
    const auto d = ArtifactDataset(input.at("dataset"));
    const auto model = input.value("model", Json{{"model_path", "/unused"}});
    const auto ref = d.at("dataset_artifact");
    auto cache =
        root + "/dataset-cache/" + ref.at("manifest_sha256").get<std::string>();
    Json prior_sources = Json::array();
    for (const auto &prior : store.LoadModelTrainingJobs()) {
      if (prior.status != "completed" || prior.node_name != node ||
          prior.method == "dataset_prepare")
        continue;
      const auto previous = Json::parse(prior.training_config_json);
      if (previous.value("dataset_artifact", Json::object()) == ref &&
          previous.contains("dataset_root")) {
        cache = previous.at("dataset_root").get<std::string>();
      }
      for (const auto &source :
           previous.value("dataset_sources", Json::array()))
        prior_sources.push_back(source);
    }
    config["dataset_artifact"] = ref;
    config["dataset_version"] = ref.at("version");
    config["dataset_root"] = cache;
    config["validation_source"] = "validation.jsonl";
    config["word_vocabulary_source"] = "words.json";
    Json sources = Json::array();
    for (auto source : d.value("dataset_sources", Json::array())) {
      auto sc = root + "/dataset-cache/" +
                source.at("dataset_artifact")
                    .at("manifest_sha256")
                    .get<std::string>();
      for (const auto &prior : prior_sources)
        if (prior.at("dataset_artifact") == source.at("dataset_artifact")) {
          if (prior.contains("cache_root"))
            sc = prior.at("cache_root").get<std::string>();
          else if (std::filesystem::path(
                       prior.value("dataset_root", std::string{}))
                       .filename() == "prepared")
            sc = std::filesystem::path(
                     prior.at("dataset_root").get<std::string>())
                     .parent_path()
                     .string();
        }
      source["cache_root"] = sc;
      source["dataset_root"] = sc + "/prepared";
      sources.push_back(source);
    }
    config["dataset_sources"] = sources;
    if (type == "train" && config.contains("source_sampling_weights") &&
        !config["source_sampling_weights"].empty()) {
      const auto &weights = config.at("source_sampling_weights");
      if (weights.size() != sources.size())
        throw std::invalid_argument("Set one training weight for every dataset source.");
      for (const auto &source : sources)
        if (!weights.contains(source.at("name").get<std::string>()))
          throw std::invalid_argument("A training source weight is missing.");
    }
    if (type != "verify" && d.value("verified_node", std::string{}) != node)
      throw std::invalid_argument(
          "Connect Prepare inputs on this execution node before GPU work.");
    const bool eval =
        type == "evaluate" || type == "device" || type == "calibrate";
    const auto method = type == "cache"       ? std::string("ctc_cache")
                        : type == "calibrate" ? std::string("ctc_calibrate")
                        : type == "audit"     ? std::string("ctc_audit")
                        : eval ? s.value("method", std::string("ctc_evaluate"))
                               : s.value("method", std::string("sft_lora"));
    if (method.starts_with("ctc_") &&
        d.value("inspection", Json::object())
                .value("dataset_format", std::string("speech_jsonl")) !=
            "speech_jsonl")
      throw std::invalid_argument(
          "Select a speech dataset for speech training or evaluation.");
    job["method"] = method;
    job["runner_profile"] =
        method.starts_with("ctc_") ? "hf-audio-ctc" : "hf-trl-sft";
    job["dataset_format"] =
        method.starts_with("ctc_")
            ? "speech_jsonl"
            : d.value("inspection", Json::object())
                  .value("dataset_format", std::string("json"));
    job["dataset_source"] =
        cache + "/prepared/" +
        (eval ? s.value("split", std::string("test")) : std::string("train")) +
        ".jsonl";
    job["base_model_path"] =
        eval ? model.at("model_path")
             : model.value("base_model_path", model.at("model_path"));
    job["model_id"] = model.value("model_id", std::string{});
    if (type == "train" && method.starts_with("ctc_") &&
        model.value("artifact_type", std::string{}) == "asr")
      config["initial_reader_path"] = model.at("model_path");
    if (method == "sft_evaluate" && model.contains("base_model_path")) {
      job["base_model_path"] = model.at("base_model_path");
      config["adapter_path"] = model.at("model_path");
      if (model.value("training_method", std::string{}) == "sft_qlora")
        config["quantization"] = "nf4";
    }
    if (model.contains("node_name") && model["node_name"] != node)
      throw std::invalid_argument(
          "Move the model to the execution node before this block starts.");
    if (type == "cache" && model.value("artifact_type", std::string{}) == "asr")
      config["vocabulary_root"] = model.at("model_path");
    if (type == "audit")
      config["split"] = "train";
    if (eval) config["evaluation_model_result_id"] = model.value("workflow_result_id", std::string{});
    if (type == "calibrate") {
      config["encoder_base_model_path"] = model.value("base_model_path", model.at("model_path"));
      config["reader_training_config"] = model.value("reader_training_config", Json::object());
      if (s.value("checkpoint_mode", std::string("exported")) == "all_saved") {
        config["calibration_checkpoints"] = Json::array();
        const auto source = store.LoadModelTrainingJob(
            model.value("source_job_id", std::string{}));
        if (!source || source->method != "ctc_head")
          throw std::invalid_argument(
              "All saved checkpoints require a frozen-reader training output.");
        {
          if (source->node_name != node)
            throw std::invalid_argument(
                "Compare saved checkpoints on their source node.");
          const auto report = JobReport(store, source->id);
          std::map<int, std::string> candidates;
          std::map<int, std::string> candidate_hashes;
          const auto reader_candidates =
              report.value("reader_candidates", Json::array());
          if (reader_candidates.empty())
            for (const auto &checkpoint :
                 SavedCheckpointSteps(source->output_root, report))
              candidates[checkpoint.at("step").get<int>()] =
                  checkpoint.at("path").get<std::string>() +
                  "/model.safetensors";
          for (const auto &checkpoint : reader_candidates) {
            const int step = checkpoint.at("step");
            const auto path =
                std::filesystem::path(checkpoint.at("path").get<std::string>())
                    .lexically_normal();
            const auto expected = std::filesystem::path(source->output_root) /
                                  "reader-candidates" /
                                  ("step-" + std::to_string(step)) /
                                  "model.safetensors";
            if (step <= 0 || path != expected)
              throw std::invalid_argument(
                  "The saved reader candidate has an invalid location.");
            candidates[step] = path.string();
            candidate_hashes[step] = checkpoint.at("sha256");
          }
          for (const auto &[step, path] : candidates)
            config["calibration_checkpoints"].push_back(
                {{"label", "step-" + std::to_string(step)},
                 {"step", step},
                 {"job_id", source->id},
                 {"path", path},
                 {"expected_sha256", candidate_hashes[step]}});
        }
        if (config.at("calibration_checkpoints").size() + 1 >
            s.value("max_checkpoint_candidates", std::size_t{32}))
          throw std::invalid_argument(
              "Increase the checkpoint candidate limit or save fewer "
              "checkpoints during training.");
      }
    }
    if (type == "calibrate" && input.contains("baseline"))
      config["baseline_evaluation"] =
          input.at("baseline")
              .value("original_evaluation",
                     input.at("baseline").at("evaluation"));
    if (input.contains("features")) {
      if (type == "train" && method != "ctc_head")
        throw std::invalid_argument(
            "Cached audio features require the frozen Speech reader method.");
      const auto feature = input.at("features").at("feature_cache_path");
      if (config.contains("feature_cache_paths") &&
          !config["feature_cache_paths"].empty()) {
        auto &paths = config["feature_cache_paths"];
        if (std::find(paths.begin(), paths.end(), feature) == paths.end())
          paths.push_back(feature);
      } else
        config["feature_cache_path"] = feature;
      if (input.at("features").at("node_name") != node)
        throw std::invalid_argument(
            "Feature cache and training must use the same compute node.");
    }
    config["storage_publication"] = {
        {"node_name", ref.at("storage_node_name")},
        {"relative_root",
         "training/workflows/" + run.at("id").get<std::string>()}};
    config["gpu_budget_hours"] = run.at("budget").at("limit_hours");
    config["gpu_budget_path"] =
        root + "/" + run.at("id").get<std::string>() + "/gpu-budget.jsonl";
  }
  if (type == "verify") {
    job["method"] = "dataset_prepare";
    job["runner_profile"] = "speech-data";
    job["base_model_path"] = job.at("output_root");
    job["dataset_format"] = "speech_jsonl";
    config["input_preparation"] = true;
    config["gpu_ids"] = Json::array();
    config["workflow_dataset"] = input.at("dataset");
    config.erase("storage_publication");
    config.erase("gpu_budget_path");
    config.erase("gpu_budget_hours");
  }
  // Resource and storage bindings cannot be replaced by advanced settings.
  if (s.contains("min_free_disk_gib")) {
    const auto gib = config.at("min_free_disk_gib").get<double>();
    config.erase("min_free_disk_gib");
    if (gib > 0)
      config["min_free_disk_bytes"] =
          static_cast<std::uint64_t>(std::ceil(gib * 1024 * 1024 * 1024));
  }
  ApplyCompletionPolicy(definition, s, config);
  job["training_config"] = config;
  return job;
}
} // namespace

Json TrainingWorkflowCatalog(const Json &executors) {
  static const Json catalog = Json::parse(
#ifdef _MSC_VER
#include "msvc/training_workflow_catalog.inc"
#else
#include "training_workflow_catalog.inc"
#endif
  );
  auto result = catalog;
  for (auto &block : result["blocks"]) {
    const bool train = block.at("type") == "train";
    if (train)
      block["fields"].insert(block["fields"].begin(), TrainingPlacementField());
    block["category"] = train ? "train" : "process";
    block["completion_policy"] = train ? "training_limit" : "until_result";
    if (!train)
      block["fields"].erase(
          std::remove_if(block["fields"].begin(), block["fields"].end(),
                         [](const Json &field) {
                           return field.at("key") == "max_minutes";
                         }),
          block["fields"].end());
    for (auto &port : block["inputs"])
      if (port.at("type") == "dataset")
        port["formats"] =
            Json::array({"naim-speech-dataset-v1", "naim-text-dataset-v1"});
    if (block.at("output") == "dataset") {
      Json formats =
          Json::array({"naim-speech-dataset-v1", "naim-text-dataset-v1"});
      if (block.at("type") == "prepare")
        formats = Json::array({"naim-speech-dataset-v1"});
      else if (block.at("type") == "prepare_text")
        formats = Json::array({"naim-text-dataset-v1"});
      block["outputs"] = Json::array(
          {{{"key", "output"}, {"type", "dataset"}, {"formats", formats}}});
    }
  }
  for (const auto &block : TrainingControlBlocks()) result["blocks"].push_back(block);
  for (const auto &block : TrainingExecutorBlocks(executors))
    result["blocks"].push_back(block);
  return result;
}

Json TrainingWorkflowEstimate(const Json &graph, const Json &executors,
                              double budget_hours, ControllerStore *store) {
  Json storage = Json::object();
  std::map<std::string, std::set<std::string>> inputs;
  std::map<std::string, Json> artifacts;
  bool disk_complete = true;
  for (const auto &block : graph.at("nodes"))
    if (block.at("type") == "artifact" && store) {
      const auto value =
          TrainingArtifact(*store, block.at("settings").at("artifact_id"));
      std::function<void(const Json &)> add = [&](const Json &item) {
        if (!item.contains("sha256") || !item.contains("size_bytes")) {
          disk_complete = false;
          return;
        }
        const std::string sha = item.at("sha256");
        inputs[block.at("id")].insert(sha);
        artifacts[sha] = item;
        for (const auto &child :
             item.value("dependency_bindings", Json::object()))
          add(child);
      };
      add(value);
    }
  // Propagate known source identities over the DAG. Unknown produced sizes
  // remain explicit; this is a conservative upper bound, not a guarantee.
  for (std::size_t pass = 0; pass < graph.at("nodes").size(); ++pass) {
    bool changed = false;
    for (const auto &edge : graph.value("edges", Json::array())) {
      if (edge.value("targetHandle", std::string{}) == "after")
        continue;
      auto &target = inputs[edge.at("target")];
      const auto old = target.size();
      const auto &source = inputs[edge.at("source")];
      target.insert(source.begin(), source.end());
      changed |= old != target.size();
    }
    if (!changed)
      break;
  }
  std::map<std::string, std::set<std::string>> node_inputs;
  Json actions = Json::array();
  double gpu_hours = 0, wall_minutes = 0;
  for (const auto &block : graph.at("nodes")) {
    const auto type = block.at("type").get<std::string>();
    const auto definition = Definition(type, executors);
    const auto settings = Settings(block, executors);
    const bool reuse = type == "cache" &&
                       !settings.value("reuse_job_id", std::string{}).empty();
    const bool timed = definition.value("category", std::string{}) == "train";
    const auto minutes = reuse || !timed ? 0.0 : settings.value("max_minutes", 0.0);
    const auto gpus = settings.value("gpu_ids", Json::array());
    const auto peer = LoraPeer(settings);
    const auto placement = ReadTrainingPlacement(settings);
    const auto gpu_count = placement ? placement->world_size
                                     : gpus.size() + (peer.empty() ? 0 : 1);
    const double hours = minutes * (reuse ? 0 : gpu_count) / 60;
    Json resources = Json::object();
    if (type.starts_with("runtime."))
      resources = TrainingExecutorOperation(executors, type)
                      .at("operation")
                      .at("resources");
    const auto node_name = settings.value("node_name", std::string{});
    if (!storage.contains(node_name))
      storage[node_name] = Json::object();
    const auto disk = resources.value("disk_usage", Json::object());
    std::uint64_t known_inputs = 0, known_models = 0, known_checkpoints = 0;
    for (const auto &sha : inputs[block.at("id")]) {
      const auto &value = artifacts.at(sha);
      const auto bytes = value.at("size_bytes").get<std::uint64_t>();
      known_inputs += bytes;
      if (value.value("kind", std::string{}) == "model")
        known_models += bytes;
      if (value.value("kind", std::string{}) == "checkpoint")
        known_checkpoints += bytes;
      if (node_inputs[node_name].insert(sha).second)
        storage[node_name]["known_input_bytes"] =
            storage[node_name].value("known_input_bytes", std::uint64_t{0}) +
            bytes;
    }
    const auto minimum = std::max(
        resources.value("min_disk_mb", std::uint64_t{0}) * 1024 * 1024,
        static_cast<std::uint64_t>(settings.value("workspace_disk_gib", 0.0) *
                                   1024 * 1024 * 1024));
    const auto writes = std::max(
        minimum, TrainingExecutorWriteEstimate(disk, known_inputs, known_models,
                                               known_checkpoints));
    if (!node_name.empty()) {
      storage[node_name]["write_upper_bound_bytes"] =
          storage[node_name].value("write_upper_bound_bytes",
                                   std::uint64_t{0}) +
          writes;
      storage[node_name]["complete"] =
          storage[node_name].value("complete", true) &&
          disk.value("complete", false);
      disk_complete &= disk.value("complete", false);
    }
    const auto steps = type.starts_with("runtime.")
                           ? settings.value("parameters", Json::object())
                                 .value("max_steps", Json())
                           : settings.value("max_steps", Json());
    actions.push_back(
        {{"block_id", block.at("id")},
         {"label", block.value("label", definition.at("label"))},
         {"node_name", settings.value("node_name", std::string{})},
         {"gpu_ids", gpus},
         {"duration_cap_minutes", timed ? Json(minutes) : Json(nullptr)},
         {"gpu_hour_cap", timed || gpus.empty() ? Json(hours) : Json(nullptr)},
         {"completion_policy", timed ? "training_limit" : "until_result"},
         {"max_steps", steps},
         {"resource_minimums", resources},
         {"measurement_status", "not_profiled"}});
    if (placement) {
      actions.back()["training_placement"] = settings.at("training_placement");
      actions.back()["gpu_count"] = gpu_count;
      for (std::size_t index = 1; index < placement->workers.size(); ++index) {
        const auto &member = placement->workers[index].node_name;
        for (const auto &sha : inputs[block.at("id")])
          if (node_inputs[member].insert(sha).second)
            storage[member]["known_input_bytes"] =
                storage[member].value("known_input_bytes", std::uint64_t{0}) +
                artifacts.at(sha).at("size_bytes").get<std::uint64_t>();
        storage[member]["complete"] = false;
        disk_complete = false;
      }
    }
    if (!peer.empty()) {
      actions.back()["lora_peer_node"] = peer;
      actions.back()["lora_peer_gpu"] = settings.value("lora_peer_gpu", std::string("0"));
      for (const auto &sha : inputs[block.at("id")])
        if (node_inputs[peer].insert(sha).second)
          storage[peer]["known_input_bytes"] =
              storage[peer].value("known_input_bytes", std::uint64_t{0}) +
              artifacts.at(sha).at("size_bytes").get<std::uint64_t>();
      storage[peer]["complete"] = false;
      disk_complete = false;
    }
    gpu_hours += hours;
    wall_minutes += minutes;
  }
  return {
      {"schema_version", 1},
      {"actions", actions},
      {"gpu_hour_cap", gpu_hours},
      {"serial_duration_cap_minutes", wall_minutes},
      {"budget_hours", budget_hours},
      {"budget_covers_all_caps", budget_hours >= gpu_hours},
      {"measurement_status", "not_profiled"},
      {"storage_estimate_complete", disk_complete},
      {"storage", storage},
      {"storage_estimate_kind", "conservative_upper_bound"},
      {"explanation",
       "These are training limits, not the total run duration. Other actions "
       "continue until their result is complete. GPU checks use the same "
       "experiment budget; leave capacity for them. Memory and transfer "
       "estimates need profiling."}};
}

Json TrainingWorkflowBudget(ControllerStore &store, const Json &run) {
  if (run.value("execution_contract_version", 0) == 2)
    return TrainingBudgetLedger(store.db_path())
        .RunUsage(run.at("id"), run.at("budget").at("limit_hours"));
  double used = 0, reserved = 0;
  for (const auto &stage : run.at("stages"))
    if (!stage.value("reused", false))
      for (const auto &id : stage.at("job_ids")) {
        const auto job = store.LoadModelTrainingJob(id);
        if (!job)
          continue;
        for (const auto &assignment : store.LoadHostAssignments(
                 job->node_name, std::nullopt, "training:" + job->id)) {
          if (assignment.assignment_type != "model-training-run")
            continue;
          const auto payload =
              Json::parse(assignment.desired_state_json, nullptr, false);
          const auto config =
              payload.is_object()
                  ? payload.value("training_config", Json::object())
                  : Json::object();
          const double allowance = config.value("workflow_reserved_hours", 0.0);
          const auto progress =
              Json::parse(assignment.progress_json, nullptr, false);
          const auto report = progress.is_object()
                                  ? progress.value("report", Json::object())
                                  : Json::object();
          const bool live =
              assignment.status == HostAssignmentStatus::Pending ||
              assignment.status == HostAssignmentStatus::Claimed;
          const bool retained =
              report.value("compute_status", std::string{}) == "completed" ||
              report.value("storage_publication", Json::object())
                      .value("status", std::string{}) == "failed";
          if (live && !retained)
            reserved += allowance;
          else if (report.contains("elapsed_seconds"))
            used += report.at("elapsed_seconds").get<double>() *
                    report.value("gpu_count", 0) / 3600;
          else
            used += allowance;
        }
      }
  auto budget = run.at("budget");
  budget["used_hours"] = used;
  budget["reserved_hours"] = reserved;
  budget["remaining_hours"] =
      std::max(0.0, budget.at("limit_hours").get<double>() - used - reserved);
  return budget;
}

Json ValidateTrainingWorkflow(const Json &graph, const Json &executors,
                              const Json &stages) {
  const Json context = {{"executors", executors}, {"stages", stages}};
  const auto scope = [&](const std::string &id) {
    return TrainingStageExecutors(context, id);
  };
  Json errors = Json::array();
  auto error = [&](const std::string &block, const std::string &message) {
    errors.push_back({{"block_id", block}, {"message", message}});
  };
  if (!graph.is_object() || !graph.contains("nodes") ||
      !graph["nodes"].is_array() || graph["nodes"].empty() ||
      graph["nodes"].size() > 100 || !graph.contains("edges") ||
      !graph["edges"].is_array() || graph["edges"].size() > 400)
    return {{"ok", false},
            {"errors",
             Json::array(
                 {{{"message",
                    "Use 1 to 100 blocks and at most 400 connections."}}})}};
  std::map<std::string, Json> nodes;
  std::map<std::string, std::vector<std::string>> next;
  std::map<std::string, int> degree;
  for (const auto &b : graph["nodes"]) {
    try {
      const auto id = b.at("id").get<std::string>();
      if (!ValidId(id) || nodes.contains(id)) {
        error(id, "Block IDs must be distinct and valid.");
        continue;
      }
      auto def = Definition(b.at("type"), scope(id));
      if (b.value("version", 1) != 1)
        error(id, "Block version is unsupported.");
      nodes[id] = b;
      degree[id] = 0;
      auto settings = Settings(b, scope(id));
      for (const auto &stage : stages)
        if (stage.at("key") == id &&
            stage.value("recovery_input", Json::object())
                    .value("mode", std::string{}) == "full_state")
          settings["parameters"] = stage.at("recovery_input").at("parameters");
      if (b.at("type").get<std::string>().starts_with("runtime.")) {
        const auto binding = TrainingExecutorOperation(scope(id), b.at("type"));
        TrainingExecutorParameters(binding.at("operation"), settings.at("parameters"));
      }
      if (b.at("type") == "model" &&
          (!settings.at("model_path").is_string() ||
           !std::filesystem::path(settings.at("model_path").get<std::string>())
                .is_absolute()))
        error(id, "Select a model location before starting.");
      if (b.at("type") == "model" && settings.value("model_id", std::string{}).starts_with("reader:") &&
          settings.value("source_job_id", std::string{}) != settings.at("model_id").get<std::string>().substr(7))
        error(id, "Select the saved reader again to attach its exact trained "
                  "weights.");
      if (b.at("type") == "prepare" || b.at("type") == "prepare_text")
        for (const auto *key : {"repository", "revision", "version"})
          if (!settings.at(key).is_string() ||
              settings.at(key).get<std::string>().empty())
            error(id, std::string("Set ") + key + " before starting.");

      if (b.at("type") == "checkpoint" &&
          settings.value("source_job_id", std::string{}).empty())
        error(id, "Select a training action with saved checkpoints.");

      if (b.at("type") == "calibrate" &&
          settings.value("selection_subsets", Json::array()).empty())
        error(id, "Select development scoring subsets for calibration.");
      if (b.at("type") == "calibrate") {
        const auto biases = settings.at("blank_bias_candidates");
        bool valid =
            biases.is_array() && !biases.empty() && biases.size() <= 21;
        bool zero = false;
        std::set<double> distinct;
        if (biases.is_array())
          for (const auto &bias : biases) {
            if (!bias.is_number() || !std::isfinite(bias.get<double>()) ||
                std::abs(bias.get<double>()) > 10) {
              valid = false;
              continue;
            }
            const auto value = bias.get<double>();
            valid &= distinct.insert(value).second;
            zero |= value == 0;
          }
        if (!valid)
          error(id, "Blank bias candidates: use 1 to 21 distinct numbers from "
                    "-10 to 10.");
        else if (!zero)
          error(id, "Blank bias candidates: include 0 to check the original "
                    "decoder.");
      }
      try {
        if (!LoraPeer(settings).empty() && b.at("type") != "train")
          throw std::invalid_argument("Paired LoRA requires a Train model block.");
        ValidateLoraPair(settings, settings.value("node_name", std::string{}),
                         settings.value("method", std::string{}));
      } catch (const std::exception &exception) {
        error(id, exception.what());
      }
      if (b.at("type") == "audit" &&
          settings.value("audit_sources", Json::array()).empty())
        error(id, "Select training sources for the label audit.");
      for (const auto &f : def.at("fields")) {
        const auto key = f.at("key").get<std::string>();
        const auto v = settings.at(key);
        const auto t = f.at("type").get<std::string>();
        if (t == "number" &&
            (!v.is_number() || !std::isfinite(v.get<double>()) ||
             (f.contains("min") && v.get<double>() < f["min"].get<double>()) ||
             (f.contains("max") && v.get<double>() > f["max"].get<double>())))
          error(id, f.at("label").get<std::string>() +
                        ": use a value within the allowed range.");
        if (t == "boolean" && !v.is_boolean())
          error(id, f.at("label").get<std::string>() + ": select on or off.");
        if (t == "string_list" || t == "number_list") {
          bool valid = v.is_array() && v.size() <= 100;
          std::set<std::string> seen;
          if (valid)
            for (const auto &item : v) {
              valid &=
                  t == "string_list"
                      ? item.is_string() && !item.get<std::string>().empty()
                      : item.is_number() && std::isfinite(item.get<double>()) &&
                            std::abs(item.get<double>()) <= 10;
              valid &= seen.insert(item.dump()).second;
            }
          if (!valid)
            error(id, f.at("label").get<std::string>() +
                          ": use distinct valid values.");
        }
        if (t == "source_weights" || t == "named_limits") {
          bool valid = v.is_object(), positive = v.empty() || t == "named_limits";
          if (v.is_object())
            for (auto it = v.begin(); it != v.end(); ++it) {
              const auto &weight = it.value();
              valid &= !it.key().empty() && weight.is_number() &&
                       std::isfinite(weight.get<double>()) &&
                       weight.get<double>() >= 0;
              positive |= weight.is_number() && weight.get<double>() > 0;
            }
          if (!valid || !positive)
            error(id, "Use nonnegative source weights with a positive total.");
        }
        if (t == "gpus" &&
            !(b.at("type") == "cache" &&
              !settings.value("reuse_job_id", std::string{}).empty()) &&
            (!v.is_array() || v.empty()))
          error(id, "Select at least one GPU.");
        if (t == "gpus" && v.is_array()) {
          std::set<std::string> devices;
          for (const auto &gpu : v)
            if (!gpu.is_string() || gpu.get<std::string>().empty() ||
                !devices.insert(gpu.get<std::string>()).second)
              error(id, "Select distinct GPU identifiers.");
        }
        if ((t == "node" || t == "dataset") &&
            (!v.is_string() ||
             (v.get_ref<const std::string &>().empty() && !f.value("optional", false))))
          error(id, "Select " + f.at("label").get<std::string>() + ".");
        if (t == "split" && (!v.is_string() || !ValidId(v.get<std::string>())))
          error(id, "Select a valid dataset split name.");
        if (t == "select") {
          bool valid = false;
          for (const auto &o : f["options"])
            valid |= o[0] == v;
          if (!valid)
            error(id, "Select a supported value for " +
                          f.at("label").get<std::string>() + ".");
        }
      }
    } catch (const std::exception &e) {
      error("", e.what());
    }
  }
  std::set<std::string> bindings;
  std::set<std::string> connections;
  std::map<std::string, unsigned> input_counts;
  for (const auto &e : graph["edges"])
    try {
      const auto from = e.at("source").get<std::string>(),
                 to = e.at("target").get<std::string>(),
                 port = e.at("targetHandle").get<std::string>();
      if (!nodes.contains(from) || !nodes.contains(to)) {
        error(to, "Connect existing blocks.");
        continue;
      }
      bool valid = false;
      bool multiple = false;
      const auto target_definition =
          Definition(nodes[to].at("type"), scope(to));
      for (const auto &p : target_definition.at("inputs"))
        if (p.at("key") == port) {
          multiple = p.value("multiple", false);
          const auto accepted = p.value("accepts", Json::array({p.at("type")}));
          const auto source_definition =
              Definition(nodes[from].at("type"), scope(from));
          Json output = source_definition.at("output");
          Json descriptor = Json::object();
          if (source_definition.contains("outputs")) {
            const auto handle = e.value("sourceHandle", std::string("output"));
            const auto &ports = source_definition.at("outputs");
            const auto source_port = std::find_if(ports.begin(), ports.end(), [&](const Json &value) { return value.at("key") == handle; });
            if (source_port == ports.end()) {
              error(from, "Select an existing output port.");
              continue;
            }
            output = source_port->at("type");
            descriptor = *source_port;
          }
          valid = port == "after" || p.at("type") == "artifact" || output == "artifact" ||
                  std::find(accepted.begin(), accepted.end(), output) != accepted.end();
          if (valid && port != "after") {
            const auto offered = descriptor.value("formats", Json::array());
            const auto required = p.value("formats", Json::array());
            if (!offered.empty() && !required.empty() &&
                std::none_of(
                    offered.begin(), offered.end(), [&](const Json &format) {
                      return std::find(required.begin(), required.end(),
                                       format) != required.end();
                    }))
              error(to, "The dataset or model format is incompatible. Add a "
                        "conversion block.");
          }
        }
      if (!valid)
        error(to, "The connection has an incompatible input type.");
      if (!bindings.insert(to + ":" + port).second && !multiple)
        error(to, "Each input accepts one connection.");
      if (++input_counts[to + ":" + port] > 256)
        error(to, "An input can contain at most 256 artifacts.");
      if (!connections
               .insert(
                   Json::array({from,
                                e.value("sourceHandle", std::string("output")),
                                to, port})
                       .dump())
               .second)
        error(to, "The same output is connected to this input twice.");
      next[from].push_back(to);
      degree[to]++;
    } catch (const std::exception &e2) {
      error("", e2.what());
    }
  for (const auto &[id, b] : nodes) {
    const auto def = Definition(b.at("type"), scope(id));
    for (const auto &p : def.at("inputs"))
      if (p.at("required").get<bool>() &&
          !bindings.contains(id + ":" + p.at("key").get<std::string>()))
        error(id, "Connect the " + p.at("key").get<std::string>() + " input.");
  }
  std::vector<std::string> ready;
  for (const auto &[id, d] : degree)
    if (!d)
      ready.push_back(id);
  std::size_t visited = 0;
  while (!ready.empty()) {
    auto id = ready.back();
    ready.pop_back();
    ++visited;
    for (const auto &dest : next[id])
      if (--degree[dest] == 0)
        ready.push_back(dest);
  }
  if (visited != nodes.size())
    error("", "Remove the dependency cycle before starting.");
  if (visited == nodes.size())
    for (const auto &[id, block] : nodes)
      if (block.at("type") == "cleanup_artifacts" && !next[id].empty())
        error(id, "Put artifact cleanup at the end of its graph.");
  if (visited == nodes.size())
    for (const auto &[id, block] : nodes) {
      if (block.at("type") != "release_workspaces")
        continue;
      const auto settings = Settings(block, scope(id));
      if (!settings.value("enabled", true))
        continue;
      if (std::any_of(next[id].begin(), next[id].end(), [&](const std::string &target) {
            return nodes.at(target).at("type") != "cleanup_artifacts";
          }))
        error(id, "Only checked artifact cleanup can follow workspace release.");
      if (!settings.at("options").value("source_run", std::string{}).empty())
        continue;
      std::size_t actions = 0;
      for (const auto &[source, node] : nodes) {
        if (source == id || node.at("type") == "release_workspaces")
          continue;
        const auto definition = Definition(node.at("type"), scope(source));
        if (!std::any_of(definition.at("fields").begin(),
                         definition.at("fields").end(), [](const Json &field) {
                           return field.at("key") == "node_name";
                         }))
          continue;
        ++actions;
        std::set<std::string> seen;
        std::vector<std::string> pending{source};
        bool connected = false;
        while (!pending.empty()) {
          const auto current = pending.back();
          pending.pop_back();
          if (!seen.insert(current).second)
            continue;
          connected |= current == id;
          for (const auto &target : next[current])
            pending.push_back(target);
        }
        if (!connected)
          error(id, "Connect every action before workspace release: " +
                        node.value("label",
                                   definition.at("label").get<std::string>()));
      }
      if (!actions)
        error(
            id,
            "Connect completed actions, or select a finished run to release.");
    }
  return {{"ok", errors.empty()}, {"errors", errors}};
}

namespace {
void CheckSavedArtifactInputs(ControllerStore &store, const Json &graph,
                              Json &validation) {
  if (!validation.at("ok").get<bool>() || !graph.is_object() ||
      !graph.contains("nodes") || !graph.at("nodes").is_array())
    return;
  const auto &nodes = graph.at("nodes");
  if (std::none_of(nodes.begin(), nodes.end(), [](const Json &node) {
        return node.value("type", std::string{}).starts_with("runtime.");
      }))
    return;
  for (const auto &node : nodes) {
    if (node.value("type", std::string{}) != "artifact")
      continue;
    try {
      const auto artifact =
          TrainingArtifact(store, node.at("settings").at("artifact_id"));
      if (artifact.value("artifact_contract_version", Json(0)) != 2)
        throw std::invalid_argument(
            "Import this saved package with Import a saved training package, "
            "then select its registered artifact before starting.");
    } catch (const std::exception &error) {
      validation["ok"] = false;
      validation["errors"].push_back(
          {{"block_id", node.value("id", std::string{})},
           {"message", error.what()}});
    }
  }
}

} // namespace

Json TrainingService::WorkflowResources(ControllerStore &store) const {
  Json datasets = Json::array(), models = Json::array(),
       checkpoint_jobs = Json::array(), packages = Json::array();
  std::set<std::string> bases;
  for (const auto &job : store.LoadModelTrainingJobs()) {
    if (job.hidden)
      continue;
    const auto report = JobReport(store, job.id);
    if (job.method == "ctc_head" &&
        (job.status == "completed" || job.status == "stopped")) {
      const auto steps = SavedCheckpointSteps(job.output_root, report);
      if (!steps.empty() && report.contains("artifact_path") &&
          report.value("frozen_parameters_unchanged", false) &&
          report.value("storage_publication", Json::object())
                  .value("status", std::string{}) == "verified")
        checkpoint_jobs.push_back({{"id", job.id},
                                   {"name", job.output_name},
                                   {"node_name", job.node_name},
                                   {"checkpoints", steps}});
    }
    if ((job.status != "completed" &&
         (job.status != "stopped" ||
          !CompletedModelOutput(job.status, report))))
      continue;
    const auto config = Json::parse(job.training_config_json);
    if (!config.value("input_preparation", false))
      if (const auto package = NativePackageResource(store, job, report))
        packages.push_back(*package);
    if (job.method == "dataset_prepare" &&
        !config.value("input_preparation", false)) {
      if (report.contains("dataset_artifact") &&
          report.value("inspection", Json::object()).value("valid", false))
        datasets.push_back({{"id", job.id},
                            {"name", job.output_name},
                            {"artifact", report.at("dataset_artifact")},
                            {"inspection", report.at("inspection")},
                            {"dataset_sources",
                             report.value("dataset_sources", Json::array())}});
    }
    if (job.method == "ctc_head" || job.method == "ctc_lora" ||
        job.method == "ctc_cache" || job.method == "ctc_calibrate") {
      const auto key = job.node_name + ":" + job.base_model_path;
      if (job.method != "ctc_calibrate" && bases.insert(key).second)
        models.push_back(
            {{"id", "base:" + job.id},
             {"name",
              std::filesystem::path(job.base_model_path).filename().string()},
             {"path", job.base_model_path},
             {"node_name", job.node_name}});
      if (job.method == "ctc_head" || job.method == "ctc_lora" ||
          job.method == "ctc_calibrate") {
        if (!report.contains("artifact_path"))
          continue;
        models.push_back(
            {{"id", "reader:" + job.id},
             {"job_id", job.id},
             {"name",
              job.output_name + (report.value("requires_calibration", false)
                                     ? " · reader for calibration"
                                     : " · selected reader")},
             {"path", config.value("encoder_base_model_path",
                                   Json(job.base_model_path))},
             {"node_name", job.node_name},
             {"reader_path", report.at("artifact_path")},
             {"calibrated", job.method == "ctc_calibrate" &&
                                report.value("complete", false) &&
                                report.value("calibration", Json::object())
                                    .value("eligible", false)},
             {"dataset_id", config.value("dataset_artifact", Json::object())
                                .value("manifest_sha256", std::string{})},
             {"dataset_version",
              config.value("dataset_artifact", Json::object())
                  .value("version", std::string{})},
             {"training_config",
              config.value("reader_training_config", config)},
             {"calibration_config",
              job.method == "ctc_calibrate" ? config : Json::object()}});
      }
    }
  }
  Json storage_nodes = Json::array();
  for (const auto &host : store.LoadRegisteredHosts())
    if (host.registration_state == "registered" &&
        (host.storage_role_enabled || host.derived_role == "storage"))
      storage_nodes.push_back(
          {{"node_name", host.node_name},
           {"connected", host.session_state == "connected"}});
  Json gpu_nodes = Json::array();
  for (const auto &observation : store.LoadHostObservations())
    if (!observation.gpu_telemetry_json.empty() &&
        !naim::DeserializeGpuTelemetryJson(observation.gpu_telemetry_json).devices.empty())
      gpu_nodes.push_back(observation.node_name);
  Json completed_runs = Json::array();
  std::map<std::string, Json> source_runs;
  for (const auto &record : store.LoadModelTrainingRuns()) {
    const auto run = Json::parse(record.payload_json);
    // These documents are already needed for completed-run choices. Reuse them
    // instead of loading a complete run separately for each saved resource.
    auto name = run.value("output_name", std::string{});
    if (name.empty())
      name = record.id;
    for (const auto &stage : run.value("stages", Json::array())) {
      if (stage.value("reused", false))
        continue;
      for (const auto &job : stage.value("job_ids", Json::array()))
        source_runs.emplace(
            job.get<std::string>(),
            Json{{"source_run_id", record.id}, {"source_run_name", name}});
    }
    if (!run.contains("graph") || run.value("hidden", false))
      continue;
    if (FinishedReleaseSource(BuildRunPayload(store, record, true)))
      completed_runs.push_back(
          {{"id", record.id}, {"name", run.value("output_name", record.id)}});
  }
  const auto qualify = [&](Json &resources) {
    for (auto &resource : resources) {
      const auto job =
          resource.value("job_id", resource.value("id", std::string{}));
      const auto source = source_runs.find(job);
      if (source == source_runs.end())
        continue;
      resource.update(source->second);
      resource["name"] =
          source->second.at("source_run_name").get<std::string>() + " · " +
          resource.value("name", job);
    }
  };
  qualify(models);
  qualify(datasets);
  qualify(checkpoint_jobs);
  return {{"datasets", datasets},
          {"models", models},
          {"packages", packages},
          {"native_sources", TrainingNativeArtifactSources(store)},
          {"checkpoint_jobs", checkpoint_jobs},
          {"storage_nodes", storage_nodes},
          {"gpu_nodes", gpu_nodes},
          {"credential_profiles", TrainingCredentialProfiles(store)},
          {"artifacts", TrainingArtifactResources(store)},
          {"completed_runs", completed_runs}};
}
ServiceResult TrainingService::WorkflowOperation(
    const AuthCredentials& caller,
    const std::string& db_path,
    TrainingAccess::Need need,
    const std::function<ServiceResult(ControllerStore&)>& operation) const {
  std::lock_guard<std::recursive_mutex> lock(Mutex());
  try {
    ControllerStore store(db_path);
    if (auto denied = TrainingAccess::Check(store, caller, need))
      return *denied;
    return operation(store);
  } catch (const Conflict& error) {
    return Result(ServiceOutcome::Conflict, {{"message", error.what()}});
  } catch (const std::exception& error) {
    return Result(ServiceOutcome::Unprocessable, {{"message", error.what()}});
  }
}

ServiceResult TrainingService::ReadRuntime(const AuthCredentials& caller,
                                           const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    return Result(ServiceOutcome::Ok,
                  {{"image", store.LoadControllerSetting("training_workflow_image").value_or("")},
                   {"scope", "new_runs_and_explicit_recovery"}});
  });
}

ServiceResult TrainingService::UpdateRuntime(const AuthCredentials& caller,
                                             const std::string& db_path,
                                             const Json& profile) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::AdministratorChange, [&](ControllerStore& store) -> ServiceResult {
    const auto image = profile.at("image").get<std::string>();
    ValidateTrainingRuntimeImage(image);
    store.UpsertControllerSetting("training_workflow_image", image);
    return Result(ServiceOutcome::Ok,
                  {{"image", store.LoadControllerSetting("training_workflow_image").value_or("")},
                   {"scope", "new_runs_and_explicit_recovery"}});
  });
}

ServiceResult TrainingService::ListArtifacts(const AuthCredentials& caller,
                                             const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    return Result(ServiceOutcome::Ok, {{"artifacts", TrainingArtifactResources(store)}});
  });
}

ServiceResult TrainingService::ListExecutors(const AuthCredentials& caller,
                                             const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    return Result(ServiceOutcome::Ok, {{"executors", TrainingExecutors(store)}});
  });
}

ServiceResult TrainingService::RegisterExecutor(const AuthCredentials& caller,
                                                const std::string& db_path,
                                                const std::string& id,
                                                const Json& executor) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::AdministratorChange, [&](ControllerStore& store) -> ServiceResult {
    auto executors = TrainingExecutors(store);
    const auto manifest = ValidateTrainingExecutor(executor);
    if (id != manifest.at("id").get<std::string>())
      throw std::invalid_argument("The executor ID must match the route.");
    auto existing = std::find_if(executors.begin(), executors.end(), [&](const Json& value) {
      return value.at("id") == manifest.at("id");
    });
    if (existing == executors.end()) {
      if (executors.size() >= 100)
        throw std::invalid_argument("The executor registry is full.");
      executors.push_back(manifest);
    } else {
      *existing = manifest;
    }
    store.UpsertControllerSetting("training.executors.v1", executors.dump());
    return Result(ServiceOutcome::Ok, {{"executor", manifest}});
  });
}

ServiceResult TrainingService::ListPlans(const AuthCredentials& caller,
                                         const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    return Result(ServiceOutcome::Ok, {{"plans", TrainingPlans(TrainingGraphExecutors(store))}});
  });
}

ServiceResult TrainingService::CreatePlanDraft(const AuthCredentials& caller,
                                               const std::string& db_path,
                                               const std::string& type,
                                               const Json& input) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    const auto executors = TrainingGraphExecutors(store);
    const auto name = input.value("output_name", std::string{});
    const double hours = input.value("gpu_budget_hours", 0.0);
    if (name.empty() || name.size() > 200 || !std::isfinite(hours) ||
        hours < 0)
      throw std::invalid_argument("Enter an experiment name and a "
                                  "nonnegative total GPU-hour allowance.");
    auto resources = WorkflowResources(store);
    resources["experiment"] = {{"output_name", name}, {"storage_node", input.value("storage_node", std::string{})}};
    auto draft = GenerateTrainingPlan(executors, type, input.at("parameters"), resources);
    auto validation = ValidateTrainingWorkflow(draft.at("graph"), executors);
    CheckSavedArtifactInputs(store, draft.at("graph"), validation);
    if (!validation.at("ok").get<bool>())
      return Result(ServiceOutcome::Unprocessable, {{"message", "The registered plan has invalid action connections."}, {"validation", validation}});
    draft["output_name"] = name;
    draft["gpu_budget_hours"] = input.at("gpu_budget_hours");
    draft["storage_node"] = input.value("storage_node", std::string{});
    draft["experiment_budget_id"] =
        input.value("experiment_budget_id", std::string{});
    return Result(ServiceOutcome::Created, {{"draft", db.SaveDraft("draft-" + Id(), draft, 0)}});
  });
}

ServiceResult TrainingService::ListBlocks(const AuthCredentials& caller,
                                          const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    auto answer = TrainingWorkflowCatalog(TrainingGraphExecutors(store));
    answer["templates"] = TrainingWorkflowTemplates::Of(answer.at("blocks"));
    return Result(ServiceOutcome::Ok, std::move(answer));
  });
}

ServiceResult TrainingService::ListResources(const AuthCredentials& caller,
                                             const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    auto resources = WorkflowResources(store);
    if (!TrainingOwnership(store, TrainingCaller::Request(caller)).CanChangeTraining())
      resources["credential_profiles"] = Json::array();
    return Result(ServiceOutcome::Ok, std::move(resources));
  });
}

ServiceResult TrainingService::ListDrafts(const AuthCredentials& caller,
                                          const std::string& db_path) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    Json items = Json::array();
    Statement q(db.db.get(), "SELECT id FROM training_drafts ORDER BY "
                             "updated_at DESC LIMIT 100");
    while (q.StepRow())
      items.push_back(db.Draft(Text(q.raw(), 0)));
    return Result(ServiceOutcome::Ok, {{"drafts", items}});
  });
}

ServiceResult TrainingService::CreateDraft(const AuthCredentials& caller,
                                           const std::string& db_path,
                                           const Json& input) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto d = input;
    d.erase("id");
    d.erase("revision");
    return Result(ServiceOutcome::Created, {{"draft", db.SaveDraft("draft-" + Id(), d, 0)}});
  });
}

ServiceResult TrainingService::ReadDraft(const AuthCredentials& caller,
                                         const std::string& db_path,
                                         const std::string& id) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto d = db.Draft(id);
    if (d.is_null())
      return Result(ServiceOutcome::NotFound, {{"message", "Draft not found."}});
    return Result(ServiceOutcome::Ok, {{"draft", d}});
  });
}

ServiceResult TrainingService::FindDraft(const AuthCredentials& caller,
                                         const std::string& db_path,
                                         TrainingAccess::Need need,
                                         const std::string& id) const {
  return WorkflowOperation(caller, db_path, need, [&](ControllerStore&) -> ServiceResult {
    if (WorkflowDb(db_path).Draft(id).is_null())
      return Result(ServiceOutcome::NotFound, {{"message", "Draft not found."}});
    return Result(ServiceOutcome::Ok, Json::object());
  });
}

ServiceResult TrainingService::EstimateDraft(const AuthCredentials& caller,
                                             const std::string& db_path,
                                             const std::string& id) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto d = db.Draft(id);
    if (d.is_null())
      return Result(ServiceOutcome::NotFound, {{"message", "Draft not found."}});
    const auto executors = TrainingGraphExecutors(store);
    return Result(ServiceOutcome::Ok,
                  {{"revision", d.at("revision")},
                   {"estimate", TrainingWorkflowEstimate(d.at("graph"), executors,
                                                         d.value("gpu_budget_hours", 0.0),
                                                         &store)}});
  });
}

ServiceResult TrainingService::UpdateDraft(const AuthCredentials& caller,
                                           const std::string& db_path,
                                           const std::string& id,
                                           const Json& input) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto d = db.Draft(id);
    if (d.is_null())
      return Result(ServiceOutcome::NotFound, {{"message", "Draft not found."}});
    if (!input.contains("revision") || input.at("revision") != d.at("revision"))
      throw Conflict("Draft changed. Reload it before saving.");
    d.update(input);
    d.erase("id");
    d.erase("updated_at");
    return Result(ServiceOutcome::Ok,
                     {{"draft", db.SaveDraft(id, d, input.at("revision"))}});
  });
}

ServiceResult TrainingService::ValidateDraft(const AuthCredentials& caller,
                                             const std::string& db_path,
                                             const std::string& id,
                                             const Json& input) const {
  return CheckDraft(caller, db_path, id, input, false);
}

ServiceResult TrainingService::StartDraft(const AuthCredentials& caller,
                                          const std::string& db_path,
                                          const std::string& id,
                                          const Json& input) const {
  return CheckDraft(caller, db_path, id, input, true);
}

ServiceResult TrainingService::CheckDraft(const AuthCredentials& caller,
                                          const std::string& db_path,
                                          const std::string& id,
                                          const Json& input,
                                          bool start) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto d = db.Draft(id);
    if (d.is_null())
      return Result(ServiceOutcome::NotFound, {{"message", "Draft not found."}});
    const auto executors = TrainingGraphExecutors(store);
    if (input.value("revision", 0) != d.at("revision"))
      throw Conflict("Save the current draft before starting.");
    auto check = ValidateTrainingWorkflow(d.value("graph", Json::object()), executors);
    CheckSavedArtifactInputs(store, d.value("graph", Json::object()),
                             check);
    if (d.value("output_name", std::string{}).empty()) {
      check["ok"] = false;
      check["errors"].push_back({{"message", "Enter a run name."}});
    }
    const bool universal = std::any_of(d.at("graph").at("nodes").begin(), d.at("graph").at("nodes").end(), [](const Json &node) { return node.at("type").get<std::string>().starts_with("runtime."); });
    if (universal) {
      const auto storage = store.LoadRegisteredHost(d.value("storage_node", std::string{}));
      if (!storage || storage->registration_state != "registered" || (!storage->storage_role_enabled && storage->derived_role != "storage")) {
        check["ok"] = false;
        check["errors"].push_back({{"message", "Select a registered storage node for the "
                         "experiment outputs."}});
      }
    }
    // Check release support before any costly action can start.
    for (const auto &block : d.at("graph").at("nodes")) {
      if (block.at("type") != "release_workspaces")
        continue;
      try {
        const auto settings = Settings(block, executors);
        if (!settings.value("enabled", true))
          continue;
        std::set<std::string> execution_nodes;
        const auto source_id =
            settings.at("options").value("source_run", std::string{});
        if (!source_id.empty()) {
          const auto source = store.LoadModelTrainingRun(source_id);
          if (!source ||
              !FinishedReleaseSource(BuildRunPayload(store, *source, true)))
            throw std::invalid_argument(
                "Select a finished Training run with no active actions.");
          const auto source_payload = Json::parse(source->payload_json);
          if (!TrainingOwnership(store, TrainingCaller::Request(caller))
                   .CanControlRun(source_payload))
            throw std::invalid_argument(kReleaseSourceOwner);
          TrainingArtifacts artifacts(store);
          for (const auto &stage : source_payload.at("stages")) {
            if (stage.value("reused", false))
              continue;
            for (const auto &id : stage.at("job_ids")) {
              const auto job = store.LoadModelTrainingJob(id);
              if (!job)
                throw std::invalid_argument("Source Training job " +
                                            id.get<std::string>() +
                                            " is unavailable.");
              if (artifacts.CanRetireWorkspace(job->id))
                execution_nodes.insert(job->node_name);
            }
          }
        } else {
          for (const auto &action : d.at("graph").at("nodes")) {
            const auto action_settings = Settings(action, executors);
            if (action_settings.contains("node_name"))
              execution_nodes.insert(action_settings.at("node_name"));
          }
        }
        for (const auto &name : execution_nodes) {
          const auto host = store.LoadRegisteredHost(name);
          if (!host || host->registration_state != "registered" ||
              host->session_state != "connected" ||
              Json::parse(host->capabilities_json)
                      .value("runtime_capabilities", Json::object())
                      .value("training_workspace_release", 0) != 1)
            throw std::invalid_argument(
                "Connect and update worker " + name +
                " before checked workspace release.");
        }
      } catch (const std::exception &error) {
        check["ok"] = false;
        check["errors"].push_back(
            {{"block_id", block.at("id")}, {"message", error.what()}});
      }
    }
    double planned_gpu_hours = 0;
    bool has_gpu_actions = false;
    for (const auto &block : d.at("graph").at("nodes")) {
      try {
        const auto settings = Settings(block, executors);
        if (const auto placement = ReadTrainingPlacement(settings)) {
          for (const auto &worker : placement->workers) {
            const auto caps = TrainingWorkerCapabilities(
                store, worker.node_name, TrainingPlacementNeedsTls(*placement));
            (void)TrainingWorkerRoot(caps);
            const auto protocol = caps.at("runtime_capabilities");
            if (block.at("type").get<std::string>().starts_with("runtime.") &&
                (protocol.value("training_executor", 0) != 1 ||
                 protocol.value("training_artifact_files", 0) != 1))
              throw std::invalid_argument("Update each worker to run checked Training executors.");
          }
        }
      } catch (const std::exception &error) {
        check["ok"] = false;
        check["errors"].push_back({{"block_id", block.at("id")}, {"message", error.what()}});
        continue;
      }
      if (!block.at("type").get<std::string>().starts_with("runtime.")) {
        const auto settings = Settings(block, executors);
        has_gpu_actions |=
            !settings.value("gpu_ids", Json::array()).empty();
        const auto peer = LoraPeer(settings);
        if (!peer.empty()) {
          try {
            for (const auto &node : {settings.at("node_name").get<std::string>(), peer})
              if (LoraHostCapabilities(store, node).at("runtime_capabilities")
                      .value("training_budget", 0) != 1)
                throw std::invalid_argument(
                    "Update both LoRA workers to enforce shared GPU leases.");
            (void)LoraPeerWorkspace(store, peer, "validation");
          } catch (const std::exception &error) {
            check["ok"] = false;
            check["errors"].push_back(
                {{"block_id", block.at("id")}, {"message", error.what()}});
          }
        }
        if (settings.contains("gpu_ids") && settings.contains("max_minutes")) {
          const auto placement = ReadTrainingPlacement(settings);
          const auto count = placement ? placement->world_size
                                       : settings.at("gpu_ids").size() + (peer.empty() ? 0 : 1);
          planned_gpu_hours += settings.at("max_minutes").get<double>() * count / 60;
        }
        if (block.at("type") == "calibrate" && settings.value("checkpoint_mode", std::string{}) == "all_saved") {
          const auto host = store.LoadRegisteredHost(settings.value("node_name", std::string{}));
          if (!host || Json::parse(host->capabilities_json).value("runtime_capabilities", Json::object()).value("reader_checkpoint_comparison", 0) != 1) {
            check["ok"] = false;
            check["errors"].push_back({{"block_id", block.at("id")}, {"message", "Update this node's worker before comparing "
                             "all saved reader checkpoints."}});
          }
        }
        continue;
      }
      try {
        const auto settings = Settings(block, executors);
        const auto remote_binding = TrainingExecutorOperation(executors, block.at("type"));
        if (remote_binding.at("executor").contains("controller_check")) {
          const auto target = remote_binding.at("executor").at("controller_check");
          const auto &operation = remote_binding.at("operation");
          const auto count = settings.at("gpu_ids").size();
          has_gpu_actions |= count > 0;
          Json spec = {{"controller_fingerprint", target.at("fingerprint")},
              {"executor", target.at("executor")}, {"operation", operation.at("id")},
              {"platform", target.at("platform")}, {"image", remote_binding.at("executor").at("image")},
              {"check_action", operation.at("check_action")}, {"node_name", settings.at("node_name")},
              {"gpu_ids", settings.at("gpu_ids")},
              {"maximum_gpu_ms", static_cast<std::int64_t>(std::floor(std::min(
                            d.value("gpu_budget_hours", 0.0) * 3600000,
                            target.at("max_gpu_ms").get<double>())))}};
          ValidateTrainingControllerCheckTarget(store, spec);
          (void)TrainingExecutorParameters(operation, settings.at("parameters"));
          if (!count || count > target.at("max_gpus").get<std::size_t>() ||
              spec.at("maximum_gpu_ms") > target.at("max_gpu_ms") ||
              std::none_of(target.at("nodes").begin(), target.at("nodes").end(),
                  [&](const Json &node) { return node.at("node_name") == settings.at("node_name") && node.at("session_state") == "connected"; }))
            throw std::invalid_argument(
                "Refresh the controller link and select a connected "
                "approved target within its GPU limit.");
          continue;
        }
        const auto host = store.LoadRegisteredHost(settings.at("node_name"));
        if (!host || host->registration_state != "registered" || host->session_state != "connected")
          throw std::invalid_argument("Select a connected registered execution node.");
        const auto capabilities = Json::parse(host->capabilities_json);
        if (capabilities.value("runtime_capabilities", Json::object()).value("training_executor", 0) != 1)
          throw std::invalid_argument(
              "Update the execution node to support registered Training "
              "executors.");
        if (capabilities.value("runtime_capabilities", Json::object()).value("training_artifact_files", 0) != 1)
          throw std::invalid_argument("Update the execution node to "
                                      "transfer checked artifact files.");
        const auto binding = TrainingExecutorOperation(executors, block.at("type"));
        const auto &operation = binding.at("operation");
        const auto parameters = TrainingExecutorParameters(operation, settings.at("parameters"));
        if (operation.contains("native_source_parameter"))
          ResolveTrainingNativeArtifactSource(
              store,
              parameters.at(operation.at("native_source_parameter")
                                .get<std::string>()),
              settings.at("node_name"));
        ResolveTrainingCredential(
            store, settings.at("node_name").get<std::string>(), operation,
            parameters);
        TrainingExecutorMounts(operation, parameters, capabilities.value("storage_root", std::string{}));
        if (operation.at("resources").at("gpu").get<bool>() &&
            capabilities.value("runtime_capabilities", Json::object())
                    .value("training_budget", 0) != 1)
          throw std::invalid_argument(
              "Update this worker to enforce shared GPU leases.");
        has_gpu_actions |= operation.at("resources").at("gpu").get<bool>();
        if (operation.value("category", std::string{}) == "train") {
          const auto placement = ReadTrainingPlacement(settings);
          const auto count = placement ? placement->world_size : settings.at("gpu_ids").size();
          if (placement && !operation.at("resources").value("training_group", false))
            throw std::invalid_argument("Install an executor with training group support.");
          planned_gpu_hours += settings.at("max_minutes").get<double>() * count / 60;
        }
      } catch (const std::exception &error) {
        check["ok"] = false;
        check["errors"].push_back({{"block_id", block.at("id")}, {"message", error.what()}});
      }
    }
    const double budget = d.value("gpu_budget_hours", 0.0);
    if ((universal || d.contains("generated_from")) && std::isfinite(budget) && planned_gpu_hours > budget + 0.000001) {
      check["ok"] = false;
      check["errors"].push_back({{"message",
            "The training limits exceed the experiment budget. Reduce "
            "training limits and leave capacity for GPU checks."}, {"planned_gpu_hours", planned_gpu_hours}});
    }
    if (!std::isfinite(budget) || budget < 0 ||
        (has_gpu_actions && budget == 0)) {
      check["ok"] = false;
      check["errors"].push_back(
          {{"message", "Use zero for file-only work. Set a positive "
                       "GPU-hour budget for GPU actions."}});
    }
    if (!start || !check.at("ok").get<bool>())
      return Result(start ? ServiceOutcome::Unprocessable : ServiceOutcome::Ok,
                       {{"validation", check}});
    const auto run_id = "wf-" + id.substr(6) + "-r" +
                        std::to_string(d.at("revision").get<int>());
    if (auto existing = store.LoadModelTrainingRun(run_id))
      return Result(ServiceOutcome::Ok, {{"run", BuildRunPayload(store, *existing)}});
    Json stages = Json::array();
    for (const auto &block : d.at("graph").at("nodes"))
      stages.push_back(
          {{"key", block.at("id")},
           {"label", block.value("label", Definition(block.at("type"), executors)
                                              .at("label")
                                              .get<std::string>())},
           {"manual", true},
           {"manual_status", "pending"},
           {"job_ids", Json::array()},
           {"attempt", 0},
           {"confirmed", false},
           {"reused", false}});
    const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
    Json run{{"id", run_id},
             {"output_name", d.at("output_name")},
             {"graph", d.at("graph")},
             {"executors", executors},
             {"storage_node", d.value("storage_node", std::string{})},
             {"schema_version", 2},
             {"draft_id", id},
             {"draft_revision", d.at("revision")},
             {"control", "running"},
             {"registered_by_user_id",
              TrainingOwnership(store, TrainingCaller::Request(caller)).CallerUserId()},
             {"created_at", now},
             {"updated_at", now},
             {"next_progress_at", Now() + 3600},
             {"stages", stages},
             {"budget",
              {{"limit_hours", budget},
               {"used_hours", 0},
               {"reserved_hours", 0}}},
             {"notifications",
              {{"enabled", true},
               {"events", Json::array({"completed", "failed", "stalled",
                                       "action_required", "goal_not_met",
                                       "progress"})},
               {"stall_minutes", 15}}}};
    auto operator_name = d.value("operator_username", std::string{});
    auto current_user =
        AuthSupportService().AuthenticateControllerUserSession(store,
                                                               caller);
    if (operator_name.empty() && current_user)
      operator_name = current_user->first.username;
    if (!operator_name.empty()) {
      const auto responsible = store.LoadUserByUsername(operator_name);
      if (!responsible || (responsible->role != "admin" &&
                           responsible->role != "training_operator"))
        throw std::invalid_argument(
            "Select an existing administrator or training operator.");
      run["operator"] = {{"username", responsible->username},
                         {"user_id", responsible->id}};
      run["notifications"]["user_id"] = responsible->id;
    }
    TrainingBudgetLedger ledger(db_path);
    auto group_id = d.value("experiment_budget_id", std::string{});
    if (group_id.empty()) {
      group_id =
          ledger
              .CreateForRun(
                  d.at("output_name"), budget,
                  run.value("operator", Json::object())
                      .value("user_id",
                             current_user ? current_user->first.id : 0),
                  current_user ? current_user->first.id : 0, run_id)
              .at("id");
    } else {
      const auto group = ledger.Read(group_id);
      if (!current_user ||
          (current_user->first.role != "admin" &&
           group.at("owner_user_id") != current_user->first.id &&
           group.at("creator_user_id") != current_user->first.id))
        throw std::invalid_argument(
            "Select an experiment budget that you own or created.");
    }
    if (caller.mcp_identity) {
      EnsureMcpSchema(db.db.get());
      run["mcp_key_id"] = caller.mcp_identity->key_id;
      Statement origin(db.db.get(),
          "INSERT OR IGNORE INTO "
          "mcp_run_origins(run_id,key_id,owner_user_id) VALUES(?1,?2,?3)");
      origin.BindText(1, run_id);
      origin.BindText(2, caller.mcp_identity->key_id);
      origin.BindInt(3, caller.mcp_identity->owner_user_id);
      origin.StepDone();
    }
    run["experiment_budget_id"] = group_id;
    run["execution_contract_version"] = 2;
    if (const auto image =
            store.LoadControllerSetting("training_workflow_image"))
      run["training_image"] = *image;
    // A deterministic run ID makes repeated Start requests idempotent.
    Statement insert(db.db.get(),
                     "INSERT OR IGNORE INTO "
                     "model_training_runs(id,payload_json) VALUES(?1,?2)");
    insert.BindText(1, run_id);
    insert.BindText(2, run.dump());
    insert.StepDone();
    db.Event(run, "started", "started", "info", "Training plan started.");
    return Result(ServiceOutcome::Accepted, {{"run", BuildRunPayload(
                          store, *store.LoadModelTrainingRun(run_id))}});
  });
}

ServiceResult TrainingService::CompareRuns(const AuthCredentials& caller,
                                           const std::string& db_path,
                                           const Json& input) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    auto ids = input.at("run_ids");
    if (!ids.is_array() || ids.size() < 2 || ids.size() > 8)
      throw std::invalid_argument("Select two to eight runs.");
    Json out = Json::array();
    for (const auto &id : ids) {
      auto r = store.LoadModelTrainingRun(id);
      if (!r)
        throw std::invalid_argument("Run not found.");
      auto run = BuildRunPayload(store, *r);
      out.push_back({{"id", id},
                     {"output_name", run.at("output_name")},
                     {"status", run.at("status")},
                     {"budget", run.value("budget", Json::object())},
                     {"stages", run.at("stages")}});
    }
    return Result(ServiceOutcome::Ok, {{"runs", out}});
  });
}

ServiceResult TrainingService::ReadRunNotifications(const AuthCredentials& caller,
                                                    const std::string& db_path,
                                                    const std::string& id) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, {{"message", "Run not found."}});
    auto raw = Json::parse(record->payload_json);
    // This also updates the state of the active jobs of the run.
    BuildRunPayload(store, *record);
    return Result(ServiceOutcome::Ok, raw.value("notifications", Json{{"enabled", false}}));
  });
}

ServiceResult TrainingService::UpdateRunNotifications(const AuthCredentials& caller,
                                                      const std::string& db_path,
                                                      const std::string& id,
                                                      const Json& input) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, {{"message", "Run not found."}});
    auto raw = Json::parse(record->payload_json);
    const TrainingOwnership ownership(store, TrainingCaller::Request(caller));
    if (auto refused = ownership.RefuseRun(raw))
      return *refused;
    // This also updates the state of the active jobs of the run.
    BuildRunPayload(store, *record);
    auto settings = input;
    if (!settings.is_object() || !settings.contains("enabled") ||
        !settings["enabled"].is_boolean())
      throw std::invalid_argument(
          "Select whether to send run notifications.");
    const std::set<std::string> allowed{"completed",    "failed",
                                        "stalled",      "action_required",
                                        "goal_not_met", "progress"};
    for (const auto &event : settings.value("events", Json::array()))
      if (!event.is_string() || !allowed.contains(event.get<std::string>()))
        throw std::invalid_argument("Unsupported run notification event.");
    if (raw.contains("operator"))
      settings["user_id"] = raw.at("operator").at("user_id");
    else if (auto user =
                 AuthSupportService().AuthenticateControllerUserSession(
                     store, caller))
      settings["user_id"] = user->first.id;
    raw["notifications"] = settings;
    if (!db.SaveRun(*record, raw))
      throw Conflict("Run changed. Reload and retry.");
    return Result(ServiceOutcome::Ok, settings);
  });
}

ServiceResult TrainingService::ReadRunSnapshot(const AuthCredentials& caller,
                                               const std::string& db_path,
                                               const std::string& id) const {
  return DescribeRun(caller, db_path, id, false);
}

ServiceResult TrainingService::ReadRunResults(const AuthCredentials& caller,
                                              const std::string& db_path,
                                              const std::string& id) const {
  return DescribeRun(caller, db_path, id, true);
}

ServiceResult TrainingService::DescribeRun(const AuthCredentials& caller,
                                           const std::string& db_path,
                                           const std::string& id,
                                           bool with_results) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::Read, [&](ControllerStore& store) -> ServiceResult {
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, {{"message", "Run not found."}});
    auto raw = Json::parse(record->payload_json);
    auto run = BuildRunPayload(store, *record);
    Json reports = Json::array();
    const auto registered_executors = TrainingExecutors(store);
    for (auto &stage : run["stages"]) {
      if (stage.contains("job_id")) {
        auto response = GetJob(TrainingCaller::Component("training.workflow"), db_path,
                               stage.at("job_id"), false);
        auto job = response.payload.value("job", Json::object());
        stage["job"] = job;
        stage["recovery_options"] = TrainingRecoveryOptions(store, stage, job);
        if (const auto placement = ReadTrainingPlacement(job.value("training_config", Json::object()))) {
          auto &options = stage["recovery_options"];
          options.erase(std::remove_if(options.begin(), options.end(), [](const auto &option) {
                          return option.value("mode", std::string{}) == "full_state";
                        }), options.end());
          const auto saved = store.LoadModelTrainingJob(job.at("id"));
          stage["training_checkpoint_available"] =
              saved && saved->runner_profile != "naim-executor" &&
              (saved->status == "failed" || saved->status == "stopped") &&
              TrainingArtifacts(store).WorkspaceReleaseState(saved->id).empty() &&
              TrainingGroupCheckpointAvailable(store, *saved, *placement);
        }
        if (!LoraPeer(job.value("training_config", Json::object())).empty()) {
          const auto state = job.at("status").get<std::string>();
          const auto checkpoints = job.value("result", Json::object())
                                       .value("checkpoints", Json::array());
          stage["lora_checkpoint_available"] =
              (state == "failed" || state == "stopped") &&
              TrainingArtifacts(store).WorkspaceReleaseState(job.at("id")).empty() &&
              std::any_of(checkpoints.begin(), checkpoints.end(), [](const Json &checkpoint) {
                return checkpoint.value("resumable", false);
              });
        }
        stage["executor_versions"] = TrainingExecutorRecoveryVersions(
            registered_executors,
            job.value("training_config", Json::object()));
        if (stage.contains("executor_manifest")) {
          const auto block = std::find_if(
              raw.at("graph").at("nodes").begin(),
              raw.at("graph").at("nodes").end(), [&](const Json &node) {
                return node.at("id") == stage.at("key");
              });
          if (block != raw.at("graph").at("nodes").end())
            stage["execution_definition"] =
                Definition(block->at("type"),
                           TrainingStageExecutors(raw, stage.at("key")));
        }
        if (job.contains("result"))
          stage["report"] = job.at("result");
      }
      if ((!stage.contains("job_id") ||
           stage.value("job", Json::object()).empty()) &&
          stage.value("manual_status", std::string("pending")) != "completed") {
        const auto &nodes = raw.at("graph").at("nodes");
        const auto block = std::find_if(nodes.begin(), nodes.end(),
            [&](const Json &node) { return node.at("id") == stage.at("key"); });
        if (block != nodes.end() &&
            block->at("type").get<std::string>().starts_with("runtime.")) {
          const auto binding = TrainingExecutorOperation(
              TrainingStageExecutors(raw, stage.at("key")), block->at("type"));
          stage["executor_versions"] = TrainingExecutorRecoveryVersions(
              registered_executors,
              {{"executor_manifest", binding.at("executor")},
               {"executor_operation", binding.at("operation").at("id")}});
        }
      }
      if (stage.contains("result"))
        reports.push_back(
            {{"block_id", stage.at("key")}, {"result", stage.at("result")}});
    }
    if (with_results)
      return Result(ServiceOutcome::Ok, {{"run", run}, {"results", reports}});
    return Result(ServiceOutcome::Ok, {{"run", run}});
  });
}

ServiceResult TrainingService::RecoverBlock(const AuthCredentials& caller,
                                            const std::string& db_path,
                                            const std::string& id,
                                            const std::string& key,
                                            const Json& recovery) const {
  return WorkflowOperation(
      caller, db_path, TrainingAccess::Need::TrainingChange, [&](ControllerStore& store) -> ServiceResult {
    WorkflowDb db(db_path);
    auto record = store.LoadModelTrainingRun(id);
    if (!record)
      return Result(ServiceOutcome::NotFound, {{"message", "Run not found."}});
    auto raw = Json::parse(record->payload_json);
    const TrainingOwnership ownership(store, TrainingCaller::Request(caller));
    if (auto refused = ownership.RefuseRun(raw))
      return *refused;
    auto run = BuildRunPayload(store, *record);
    auto requested = recovery.value("action", std::string{});
    const auto changes = recovery.value("settings", Json::object());
    const auto recovery_input = recovery.value("recovery_input", Json(nullptr));
    if (recovery.contains("executor_update") &&
        !recovery.at("executor_update").is_string())
      throw std::invalid_argument("Select an available executor version.");
    if (recovery.contains("executor_update") && requested != "new_attempt" &&
        requested != "finalize_result")
      throw std::invalid_argument("Select an executor update for a new "
                                  "attempt or CPU result verification.");
    const bool update_pending_executor = recovery.value("update_pending_executor", false);
    if (update_pending_executor && !recovery.contains("executor_update"))
      throw std::invalid_argument(
          "Select an executor update for the connected pending actions.");
    if (!recovery_input.is_null() && requested != "new_attempt")
      throw std::invalid_argument("Select a recovery source for a new attempt.");
    if (!changes.is_object())
      throw std::invalid_argument("Use named settings for the next attempt.");
    const bool change_budget = recovery.contains("gpu_budget_hours");
    if (!changes.empty() && requested != "new_attempt")
      throw std::invalid_argument("Settings changes require a new attempt.");
    if (change_budget && requested != "new_attempt" && requested != "resume_checkpoint")
      throw std::invalid_argument("Budget changes require a new attempt or checkpoint continuation.");
    std::optional<std::string> recovery_image;
    if (recovery.value("use_current_runtime", false)) {
      if (requested != "new_attempt")
        throw std::invalid_argument("A runtime update requires a new attempt.");
      recovery_image = store.LoadControllerSetting("training_workflow_image");
      if (recovery_image && recovery_image->empty())
        recovery_image.reset();
    }
    const bool update_pending = recovery.value("update_pending_runtime", false);
    if (update_pending && !recovery_image)
      throw std::invalid_argument("Select a configured runtime for pending actions.");
    auto it = std::find_if(raw["stages"].begin(), raw["stages"].end(),
                           [&](const Json &v) { return v.at("key") == key; });
    if (it == raw["stages"].end())
      return Result(ServiceOutcome::NotFound, {{"message", "Block not found."}});
    if ((requested == "new_attempt" || requested == "resume_checkpoint") &&
        raw.value("control", std::string{}) == "running" &&
        it->value("recovery_pending", false)) {
      if (it->value("recovery_request_hash", std::string{}) != naim::ComputeSha256Hex(recovery.dump()))
        throw Conflict("The next attempt is queued. Wait for dispatch before "
                       "changing it.");
      return Result(ServiceOutcome::Ok, {{"run", run}});
    }
    if (recovery_image) {
      const auto block = std::find_if(raw.at("graph").at("nodes").begin(), raw.at("graph").at("nodes").end(),
                                      [&](const Json &node) { return node.at("id") == key; });
      if (block != raw.at("graph").at("nodes").end() && block->at("type").get<std::string>().starts_with("runtime."))
        throw std::invalid_argument(
            "Registered operations keep their pinned runtime. Create a new "
            "plan to change executor versions.");
    }
    if (it->value("manual_status", std::string{}) == "completed")
      throw Conflict("Completed work cannot be restarted by recovery. Create "
                     "a new draft.");
    std::optional<std::string> recorded_job_id;
    for (const auto &candidate : it->at("job_ids")) {
      const auto candidate_id = candidate.get<std::string>();
      if (store.LoadModelTrainingJob(candidate_id)) {
        recorded_job_id = candidate_id;
      } else {
        for (const auto &host : store.LoadRegisteredHosts())
          if (!store
                   .LoadHostAssignments(host.node_name, std::nullopt,
                                        "training:" + candidate_id)
                   .empty())
            throw Conflict("This attempt has a worker assignment without its "
                           "job record. Reconcile it before recovery.");
      }
    }
    const auto apply_executor_update = [&](const Json &original) {
      const auto selected = ResolveTrainingExecutorUpdate(
          store, original, recovery.at("executor_update").get<std::string>());
      if (requested == "new_attempt")
        (*it)["executor_manifest"] = selected;
      const auto actor =
          AuthSupportService().AuthenticateControllerUserSession(store, caller);
      if (update_pending_executor)
        UpdatePendingTrainingExecutors(
            raw, key, original.at("executor_manifest"), selected,
            actor ? actor->first.id : 0);
      raw["executor_revisions"].push_back(
          {{"block_id", key},
           {"attempt", it->value("attempt", 0) +
                           (requested == "new_attempt" ? 1 : 0)},
           {"purpose", requested == "finalize_result"
                           ? "cpu_result_verification"
                           : "computation"},
           {"actor_user_id", actor ? actor->first.id : 0},
           {"before", original.at("executor_manifest")},
           {"after", selected},
           {"updated_at", ControllerTimeSupport::UtcNowSqlTimestamp()}});
      return selected;
    };
    if (recovery.contains("executor_update") && !recorded_job_id) {
      if (requested != "new_attempt")
        throw std::invalid_argument(
            "This action has no recorded result to verify.");
      const auto &nodes = raw.at("graph").at("nodes");
      const auto block = std::find_if(nodes.begin(), nodes.end(),
          [&](const Json &node) { return node.at("id") == key; });
      if (block == nodes.end() ||
          !block->at("type").get<std::string>().starts_with("runtime."))
        throw std::invalid_argument("Select a registered executor action.");
      const auto binding = TrainingExecutorOperation(
          TrainingStageExecutors(raw, key), block->at("type"));
      apply_executor_update(
          {{"executor_manifest", binding.at("executor")},
           {"executor_operation", binding.at("operation").at("id")}});
    }
    if (recorded_job_id) {
      const auto job_id = *recorded_job_id;
      const auto detail =
          GetJob(TrainingCaller::Component("training.workflow"), db_path, job_id)
              .payload.at("job");
      const auto &detail_config = detail.at("training_config");
      const auto lora_peer = LoraPeer(detail_config);
      const auto placement = ReadTrainingPlacement(detail_config);
      if (placement && recovery_input.is_object() &&
          recovery_input.value("mode", std::string{}) == "full_state")
        throw std::invalid_argument("Group continuation requires a checked executor checkpoint for each rank.");
      if (recovery_image && (placement || !lora_peer.empty()))
        throw std::invalid_argument("Set the approved runtime on both LoRA workers.");
      if (requested == "reconcile") {
        if (placement) {
          Json ids = Json::array();
          for (const auto &worker : placement->workers) {
            const auto member = LatestTrainingAssignment(store, worker.node_name, job_id);
            if (!member)
              throw Conflict("A training worker has no recorded assignment.");
            ids.push_back(QueueTrainingMemberProbe(store, *member, job_id));
          }
          return Result(ServiceOutcome::Accepted,
                        {{"probe_assignment_id", ids.front()},
                         {"probe_assignment_ids", ids},
                         {"message", "Waiting for all training workers to report."}});
        }
        if (!lora_peer.empty())
          throw Conflict("Restore both LoRA workers to report their execution state.");
        const auto assignments = store.LoadHostAssignments(
            detail.at("node_name").get<std::string>(), std::nullopt,
            "training:" + job_id);
        int original = 0;
        for (const auto &a : assignments)
          if (a.assignment_type == "model-training-run")
            original = std::max(original, a.id);
        if (!original)
          throw Conflict("No worker assignment exists for this action.");
        int generation = 1;
        for (const auto &a : store.LoadHostAssignments(
                 detail.at("node_name").get<std::string>(), std::nullopt,
                 "training-reconcile:" + job_id))
          generation = std::max(generation, a.desired_generation + 1);
        HostAssignment probe;
        probe.node_name = detail.at("node_name");
        probe.plane_name = "training-reconcile:" + job_id;
        probe.assignment_type = "model-training-control";
        probe.desired_generation = generation;
        probe.desired_state_json = Json{
            {"action", "reconcile"},
            {"job_id", job_id},
            {"node_name", detail.at("node_name")},
            {"output_root", detail.at("output_root")},
            {"assignment_id",
             original}}.dump();
        const auto probe_id = store.EnsureHostAssignment(probe);
        return Result(ServiceOutcome::Accepted,
                         {{"probe_assignment_id", probe_id},
                          {"message", "Waiting for worker confirmation."}});
      }
      if (detail.at("status") == "completed")
        throw Conflict("Completed work cannot be restarted by recovery. "
                       "Create a new draft.");
      if (Active(detail.at("status")))
        throw Conflict("Reconcile the original execution before starting "
                       "another attempt.");
      auto report = detail.value("result", Json::object());
      std::optional<Json> finalization_executor;
      if (requested == "finalize_result" &&
          !recovery.contains("executor_update"))
        throw std::invalid_argument(
            "Select a registered executor for CPU result verification.");
      if (recovery.contains("executor_update")) {
        if (recovery_input.is_object() &&
            recovery_input.value("mode", std::string{}) == "full_state")
          throw std::invalid_argument(
              "Complete training state requires its original executor. Start "
              "from graph inputs or model weights to change versions.");
        const auto original = detail.at("training_config");
        if (!original.contains("executor_manifest"))
          throw std::invalid_argument(
              "Select a registered executor action to change its version.");
        const auto selected = apply_executor_update(original);
        if (requested == "finalize_result")
          finalization_executor = selected;
      }
      if (requested == "new_attempt") {
        const auto previous = it->value("recovery_input", Json(nullptr));
        if (!recovery_input.is_null()) {
          if (!recovery_input.is_object())
            throw std::invalid_argument("Select a saved recovery mode and version.");
          auto config = detail.at("training_config");
          if (it->contains("executor_manifest"))
            config["executor_manifest"] = it->at("executor_manifest");
          const auto mode = recovery_input.at("mode").get<std::string>();
          if (mode == "full_state") {
            const auto source = TrainingRecoverySourceConfiguration(store, *it,
                recovery_input.at("version"));
            if (source.at("executor_manifest").at("id") !=
                    config.at("executor_manifest").at("id") ||
                source.at("executor_operation") !=
                    config.at("executor_operation"))
              throw std::invalid_argument("Complete state requires its "
                                          "recorded executor and operation.");
            if (source.at("executor_manifest") !=
                config.at("executor_manifest")) {
              const auto actor =
                  AuthSupportService().AuthenticateControllerUserSession(
                      store, caller);
              raw["executor_revisions"].push_back(
                  {{"block_id", key},
                   {"attempt", it->value("attempt", 0) + 1},
                   {"actor_user_id", actor ? actor->first.id : 0},
                   {"source", "complete_state"},
                   {"before", config.at("executor_manifest")},
                   {"after", source.at("executor_manifest")},
                   {"updated_at",
                    ControllerTimeSupport::UtcNowSqlTimestamp()}});
            }
            (*it)["executor_manifest"] = source.at("executor_manifest");
            config = source;
          }
          if (changes.contains("parameters")) config["executor_parameters"] = changes.at("parameters");
          if (changes.contains("gpu_ids")) config["gpu_ids"] = changes.at("gpu_ids");
          const auto artifact = ResolveTrainingRecoveryInput(store, *it, config,
              changes.value("node_name", detail.at("node_name").get<std::string>()),
              recovery_input.at("mode"), recovery_input.at("version"));
          (*it)["recovery_input"] = {{"mode", recovery_input.at("mode")},
              {"version", artifact.at("sha256")},
              {"input_key", TrainingRecoveryPort(config, artifact, mode)}};
          if (mode == "full_state") {
            (*it)["recovery_input"]["parameters"] = config.at("executor_parameters");
            (*it)["recovery_input"]["inputs"] = config.at("executor_inputs");
            (*it)["recovery_input"]["step"] = artifact.at("step");
          }
        } else it->erase("recovery_input");
        if (previous != it->value("recovery_input", Json(nullptr)))
          raw["recovery_sources"].push_back({{"block_id", key},
              {"attempt", it->value("attempt", 0) + 1}, {"before", previous},
              {"after", it->value("recovery_input", Json(nullptr))},
              {"updated_at", ControllerTimeSupport::UtcNowSqlTimestamp()}});
      }
      if (requested == "retry_transfer" || requested == "finalize_result") {
        if (requested == "retry_transfer" &&
            report.value("compute_status", std::string{}) != "completed" &&
            report.value("storage_publication", Json::object())
                    .value("status", std::string{}) != "failed")
          throw Conflict("There is no retained completed output to publish.");
        const auto assignments = store.LoadHostAssignments(
            detail.at("node_name").get<std::string>(), std::nullopt,
            "training:" + job_id);
        auto a =
            std::find_if(assignments.begin(), assignments.end(),
                         [&](const HostAssignment &v) {
                           return v.id == report.value("assignment_id", 0);
                         });
        if (a == assignments.end())
          throw Conflict("The original assignment is unavailable.");
        std::optional<std::string> payload;
        if (requested == "finalize_result") {
          if (detail.at("status") != "failed" ||
              detail.value("runner_profile", "") != "naim-executor")
            throw Conflict("Only a failed registered executor can recover an "
                           "exported result.");
          auto saved = Json::parse(a->desired_state_json);
          saved["result_finalization_image"] =
              finalization_executor->at("image");
          payload = saved.dump();
        }
        if (!store.RetryFailedHostAssignment(
                a->id,
                requested == "finalize_result"
                    ? "verify exported training output on CPU"
                    : "retry retained training output publication",
                payload))
          throw Conflict("The original assignment cannot retry result "
                         "verification or publication.");
        auto job = *store.LoadModelTrainingJob(job_id);
        job.status = "queued";
        job.phase =
            requested == "finalize_result" ? "finalizing" : "publishing";
        job.error_message.clear();
        store.UpsertModelTrainingJob(job);
        (*it)["manual_status"] = "pending";
        (*it)["error_message"] = "";
      } else if (requested == "resume_checkpoint" && placement) {
        const auto saved = store.LoadModelTrainingJob(job_id);
        if (!saved || saved->runner_profile == "naim-executor" ||
            !TrainingArtifacts(store).WorkspaceReleaseState(job_id).empty() ||
            !TrainingGroupCheckpointAvailable(store, *saved, *placement))
          throw Conflict("Keep verified checkpoints from every training worker.");
        (*it)["resume_training_job_id"] = job_id;
        (*it)["manual_status"] = "pending";
        (*it)["attempt"] = it->value("attempt", 0) + 1;
        (*it)["error_message"] = "";
        requested = "new_attempt";
      } else if (requested == "resume_checkpoint" && !lora_peer.empty()) {
        const auto checkpoints = report.value("checkpoints", Json::array());
        if (std::none_of(checkpoints.begin(), checkpoints.end(), [](const Json &checkpoint) {
              return checkpoint.value("resumable", false);
            }) || !TrainingArtifacts(store).WorkspaceReleaseState(job_id).empty())
          throw Conflict("The primary LoRA worker has no retained checkpoint.");
        (*it)["resume_lora_job_id"] = job_id;
        (*it)["manual_status"] = "pending";
        (*it)["attempt"] = it->value("attempt", 0) + 1;
        (*it)["error_message"] = "";
        requested = "new_attempt";
      } else if (requested == "resume_checkpoint") {
        throw Conflict("Select a verified native state and start a new "
                       "attempt. A finished assignment cannot run again.");
      } else if (requested == "new_attempt") {
        it->erase("resume_lora_job_id");
        it->erase("resume_training_job_id");
        if (placement)
          for (const auto &worker : placement->workers) {
            const auto member = LatestTrainingAssignment(store, worker.node_name, job_id);
            if (!member || !TrainingMemberConfirmedClosed(store, *member, job_id))
              throw Conflict("Reconcile all original training workers before a new attempt.");
          }
        const auto probe = detail.value("reconciliation", Json::object())
                               .value("result", Json::object());
        if (!placement && report.empty() &&
            probe.value("state", std::string{}) != "absent" &&
            probe.value("state", std::string{}) != "exited")
          throw Conflict("Reconcile the original worker execution before a "
                         "new attempt.");
        (*it)["manual_status"] = "pending";
        (*it)["attempt"] = it->value("attempt", 0) + 1;
        (*it)["error_message"] = "";
      } else
        throw std::invalid_argument("Choose a supported recovery action.");
    } else if (requested == "new_attempt") {
      if (it->contains("controller_check_spec")) {
        const auto original = TrainingControllerChecks(db_path, "").Inspect(it->at("controller_check_spec"));
        const auto state = original.at("state").get<std::string>();
        if (state != "failed" && state != "stopped")
          throw Conflict("Stop the original target check before starting a "
                         "new attempt.");
        raw["controller_check_history"].push_back({{"spec", it->at("controller_check_spec")}, {"result", original}});
        it->erase("controller_check_spec"); it->erase("controller_check");
      }
      if (!recovery_input.is_null())
        throw std::invalid_argument("This action has no saved attempt to continue.");
      (*it)["manual_status"] = "pending";
      (*it)["attempt"] = it->value("attempt", 0) + 1;
      (*it)["error_message"] = "";
    } else
      throw Conflict("This block has no compute attempt to recover.");
    if (!changes.empty() || change_budget) {
      auto graph = raw.at("graph");
      auto block = std::find_if(graph["nodes"].begin(), graph["nodes"].end(),
                                [&](const Json &v) { return v.at("id") == key; });
      if (block == graph["nodes"].end())
        throw std::invalid_argument("The recovery action is missing from the plan.");
      const auto before = Settings(*block, TrainingStageExecutors(raw, key));
      std::set<std::string> supported;
      const auto definition =
          Definition(block->at("type"), TrainingStageExecutors(raw, key));
      for (const auto &field : definition.at("fields"))
        supported.insert(field.at("key").get<std::string>());
      for (auto setting = changes.begin(); setting != changes.end(); ++setting)
        if (!supported.contains(setting.key()))
          throw std::invalid_argument("Choose settings from this action's parameter fields.");
      (*block)["settings"] = block->value("settings", Json::object());
      (*block)["settings"].update(changes);
      if (block->at("type") == "release_workspaces") {
        const auto source = store.LoadModelTrainingRun(
            Settings(*block, TrainingStageExecutors(raw, key))
                .at("options")
                .value("source_run", std::string{}));
        if (source && !ownership.CanControlRun(Json::parse(source->payload_json)))
          return Result(ServiceOutcome::Forbidden, {{"message", kReleaseSourceOwner}});
      }
      const auto validation = ValidateTrainingWorkflow(
          graph, raw.value("executors", Json::array()), raw.at("stages"));
      if (!validation.at("ok").get<bool>())
        return Result(ServiceOutcome::Unprocessable, {{"message", validation.at("errors").front().at("message")},
                               {"validation", validation}});
      const double old_budget = raw.at("budget").at("limit_hours");
      if (change_budget && !recovery.at("gpu_budget_hours").is_number())
        throw std::invalid_argument("Enter a numeric run GPU-hour budget.");
      const double next_budget = recovery.value("gpu_budget_hours", old_budget);
      const double spent = run.at("budget").value("used_hours", 0.0)
                         + run.at("budget").value("reserved_hours", 0.0);
      if (!std::isfinite(next_budget) || next_budget < old_budget || next_budget < spent)
        throw std::invalid_argument(
            "Use a run budget at least as large as its current limit and "
            "recorded GPU time.");
      raw["recovery_revisions"].push_back(
          {{"block_id", key},
           {"attempt", it->value("attempt", 0)},
           {"settings_before", before},
           {"settings_after",
            Settings(*block, TrainingStageExecutors(raw, key))},
           {"budget_before", old_budget},
           {"budget_after", next_budget},
           {"updated_at", ControllerTimeSupport::UtcNowSqlTimestamp()}});
      raw["graph"] = std::move(graph);
      raw["budget"]["limit_hours"] = next_budget;
    }
    if (requested == "new_attempt" && it->contains("executor_manifest")) {
      const auto block = std::find_if(
          raw.at("graph").at("nodes").begin(),
          raw.at("graph").at("nodes").end(),
          [&](const Json &node) { return node.at("id") == key; });
      if (block == raw.at("graph").at("nodes").end())
        throw std::invalid_argument(
            "The recovery action is missing from the plan.");
      const auto executors = TrainingStageExecutors(raw, key);
      const auto binding =
          TrainingExecutorOperation(executors, block->at("type"));
      (void)TrainingExecutorParameters(
          binding.at("operation"),
          Settings(*block, executors).at("parameters"));
    }
    if (requested == "new_attempt") {
      (*it)["recovery_pending"] = true;
      (*it)["recovery_request_hash"] = naim::ComputeSha256Hex(recovery.dump());
    }
    raw["control"] = "running";
    raw["error_message"] = "";
    if (recovery_image)
      (*it)["training_image"] = *recovery_image;
    if (update_pending && raw.value("training_image", std::string{}) != *recovery_image) {
      raw["runtime_revisions"].push_back({
          {"previous_image", raw.value("training_image", std::string{})},
          {"image", *recovery_image}, {"block_id", key},
          {"updated_at", ControllerTimeSupport::UtcNowSqlTimestamp()}});
      raw["training_image"] = *recovery_image;
    }
    raw["workflow_finished"] = false;
    raw["recovery_generation"] = raw.value("recovery_generation", 0) + 1;
    if (!db.SaveRun(*record, raw))
      throw Conflict("Run changed. Reload and retry.");
    return Result(ServiceOutcome::Ok,
        {{"run", BuildRunPayload(store, *store.LoadModelTrainingRun(id))}});
  });
}

void TrainingService::PumpWorkflows(const std::string &db_path,
                                    const std::string &artifacts_root) const {
  std::unique_lock<std::recursive_mutex> admission(Mutex());
  ControllerStore store(db_path);
  TrainingArtifactCleanup(store).ReconcileKeyAccess();
  WorkflowDb db(db_path);
  if (!db.Acquire())
    return;
  try {
    TrainingStorageLifecycle(store, settings_).Pump(db.lease, [&] { db.Renew(); });
    store.UpsertControllerSetting("training.storage.last_error", "");
  } catch (const std::exception &error) {
    store.UpsertControllerSetting("training.storage.last_error", error.what());
  }
  db.Renew();
  TrainingBudgetLedger ledger(db_path);
  const auto records = store.LoadModelTrainingRuns(true);
  RenewPendingReservations(store, ledger, records);
  ledger.ExpireQueued();
  admission.unlock();
  for (const auto &listed : records) {
    // Let History and run controls proceed between independent runs. Reload
    // under the same control lock so a stop, recovery or delete is respected.
    std::lock_guard<std::recursive_mutex> control(Mutex());
    const auto current_record = store.LoadModelTrainingRun(listed.id);
    if (!current_record)
      continue;
    const auto &record = *current_record;
    auto raw = Json::parse(record.payload_json);
    if (!raw.contains("graph") || raw.value("hidden", false) ||
        raw.value("workflow_finished", false))
      continue;
    if (raw.contains("mcp_key_id") && raw.value("control", std::string{}) == "running" &&
        !McpKeys(db_path).CanTrainRun(record.id)) {
      ControlRun(TrainingCaller::Component("training.workflow"), db_path, record.id, "stop",
                 Json::object());
      continue;
    }
    db.Renew();
    auto projected = BuildRunPayload(store, record);
    auto &budget = raw["budget"];
    for (auto &stage : raw["stages"]) {
      if (stage.contains("cleanup_plan_id") && stage.value("manual_status", std::string{}) == "running") {
        auto progress = TrainingArtifactCleanup(store).Inspect(stage.at("cleanup_plan_id"));
        stage["cleanup_progress"] = progress;
        if (progress.at("complete") == true) {
          stage["manual_status"] = "completed";
          stage["result"] = progress;
          stage["result"]["kind"] = "report";
        } else if (progress.at("state") == "failed") {
          stage["manual_status"] = "failed";
          stage["error_message"] = "Artifact cleanup failed. Inspect its "
                                   "worker receipt before retrying.";
        }
      }
      if (stage.contains("controller_check_spec") && raw.value("control", std::string{}) != "running" &&
          stage.value("manual_status", std::string{}) == "pending") {
        try {
          const auto status = TrainingControllerChecks(db_path, artifacts_root).Inspect(stage.at("controller_check_spec"));
          stage["controller_check"] = status;
          if (status.at("state") == "failed" || status.at("state") == "stopped" || status.at("state") == "completed")
            stage["manual_status"] = "stopped";
        } catch (const std::exception &error) { stage["error_message"] = error.what(); }
      }
      if (stage.value("reused", false))
        continue;
      for (const auto &jid : stage["job_ids"]) {
        const auto response =
            GetJob(TrainingCaller::Component("training.workflow"), db_path, jid, false);
        if (response.outcome != ServiceOutcome::Ok)
          continue;
        auto job = response.payload.at("job");
        auto report = job.value("result", Json::object());
        const auto reconciliation = job.value("reconciliation", Json::object());
        if (!ReadTrainingPlacement(job.at("training_config")) &&
            reconciliation.value("status", std::string{}) == "applied" &&
            reconciliation.value("id", 0) >
                stage.value("last_reconciled_probe", 0)) {
          const auto probe = reconciliation.value("result", Json::object());
          const auto target =
              store.LoadHostAssignment(probe.value("assignment_id", 0));
          int newest = 0;
          for (const auto &a : store.LoadHostAssignments(
                   job.at("node_name").get<std::string>(), std::nullopt,
                   "training:" + jid.get<std::string>()))
            if (a.assignment_type == "model-training-run")
              newest = std::max(newest, a.id);
          if (target && target->id == newest &&
              probe.value("job_id", std::string{}) == jid.get<std::string>() &&
              target->plane_name == "training:" + jid.get<std::string>()) {
            auto saved = *store.LoadModelTrainingJob(jid);
            if (probe.value("running", false)) {
              store.UpdateHostAssignmentStatus(
                  target->id, HostAssignmentStatus::Claimed,
                  "worker confirmed original training is running");
              saved.status = "running";
              saved.phase = "running";
              saved.error_message.clear();
              stage["manual_status"] = "pending";
            } else if (probe.contains("report")) {
              auto confirmed = probe.at("report");
              const auto state =
                  confirmed.value("status", std::string("failed"));
              store.UpdateHostAssignmentStatus(
                  target->id, HostAssignmentStatus::Claimed,
                  "worker confirmed finished training output");
              store.UpdateHostAssignmentProgress(
                  target->id, Json{{"report", confirmed}}.dump());
              store.UpdateHostAssignmentStatus(
                  target->id,
                  state == "completed" || state == "stopped"
                      ? HostAssignmentStatus::Applied
                      : HostAssignmentStatus::Failed,
                  "worker confirmed original training outcome");
              saved.status = state;
              saved.phase = state;
              stage["manual_status"] = "pending";
            } else if (raw.value("control", std::string{}) == "stopped" &&
                       saved.status == "stopping" &&
                       job.value("runner_profile", std::string{}) ==
                           "naim-executor" &&
                       ((job.at("training_config")
                             .value("gpu_ids", Json::array())
                             .empty() &&
                         !job.at("training_config").contains("gpu_lease_id")) ||
                        ClosedUnstartedReservation(ledger, raw, job,
                                                   *target)) &&
                       (probe.value("state", std::string{}) == "absent" ||
                        probe.value("state", std::string{}) == "exited")) {
              // No compute started. Keep closed GPU reservations and all
              // exported-output rules unchanged.
              store.UpdateHostAssignmentStatus(
                  target->id, HostAssignmentStatus::Superseded,
                  "The worker confirmed no execution container for the "
                  "unstarted operation.");
              saved.status = "stopped";
              saved.phase = "stopped";
              saved.error_message.clear();
              saved.updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
              stage["manual_status"] = "stopped";
            }
            store.UpsertModelTrainingJob(saved);
            stage["last_reconciled_probe"] = reconciliation.at("id");
          }
        }

        if ((job.at("status") == "failed" || job.at("status") == "stopped" || job.at("status") == "completed") &&
            job.value("runner_profile", std::string{}) == "naim-executor" &&
            report.contains("outputs") && report.at("outputs").is_object() &&
            std::any_of(report.at("outputs").begin(), report.at("outputs").end(), [](const auto &output) {
              return output.value("kind", std::string{}) == "checkpoint" ||
                  output.value("kind", std::string{}) == "model";
            }) &&
            report.value("storage_publication", Json::object()).value("status", std::string{}) == "verified" &&
            !stage.value("recovery_outputs", Json::object()).contains(jid.get<std::string>())) {
          try {
            TrainingArtifacts(store).RegisterJob(jid, raw.value("output_name", std::string{}) +
                " · " + stage.at("label").get<std::string>() + " · Recovery");
            stage["recovery_outputs"][jid.get<std::string>()] = report.at("outputs");
            stage.erase("checkpoint_recovery_error");
          } catch (const std::exception &error) {
            stage["checkpoint_recovery_error"] = error.what();
          }
        }

        const bool bounded =
            job.at("status") == "stopped" &&
            report.value("stop_reason", std::string{}) == "time_limit" &&
            (report.contains("artifact_path") ||
             report.contains("adapter_artifact_path") ||
             (report.contains("outputs") && report.at("outputs").is_object() &&
              std::any_of(report.at("outputs").begin(), report.at("outputs").end(), [](const Json &output) {
                return output.contains("path") && (output.value("kind", std::string{}) == "model" || output.value("kind", std::string{}) == "checkpoint");
              }))) &&
            report.value("storage_publication", Json::object())
                    .value("status", std::string{}) == "verified";
        if (jid == stage["job_ids"].back() &&
            (job.at("status") == "completed" || bounded)) {
          if (bounded)
            stage["confirmed"] = true;
          stage["manual_status"] = "completed";
          stage["error_message"] = "";
          stage["result"] = report;
          const auto &block = *std::find_if(
              raw["graph"]["nodes"].begin(), raw["graph"]["nodes"].end(),
              [&](const Json &b) { return b.at("id") == stage.at("key"); });
          const auto type = block.at("type").get<std::string>();
          if (type.starts_with("runtime.")) {
            if (!report.contains("outputs") || !report.at("outputs").is_object()) {
              stage["manual_status"] = "failed";
              stage["error_message"] = "The executor returned no typed outputs.";
              continue;
            }
            try {
              if (stage.value("registered_job_id", std::string{}) !=
                  job.at("id").get<std::string>()) {
                TrainingArtifacts(store).RegisterJob(
                    job.at("id"), raw.value("output_name", std::string{}) +
                                      " · " +
                                      stage.at("label").get<std::string>());
                stage["registered_job_id"] = job.at("id");
              }
            } catch (const std::exception &error) {
              stage["manual_status"] = "failed";
              stage["error_message"] = error.what();
              continue;
            }
            for (auto &output : stage["result"]["outputs"]) {
              output["node_name"] = job.at("node_name");
              if (report.contains("storage_publication")) {
                if (report.at("storage_publication").value("type", std::string{}) != "files-v2")
                output["storage_publication"] = report.at("storage_publication");
                if (output.contains("path"))
                  output["artifact_relative_path"] = std::filesystem::path(output.at("path").get<std::string>()).lexically_relative(job.at("output_root").get<std::string>()).string();
              }
            }
          }
          if (type == "train" || type == "calibrate" || type == "checkpoint") {
            stage["result"]["model_path"] = report.value(
                "artifact_path",
                report.value(
                    "adapter_artifact_path",
                    job.at("output_root").get<std::string>() +
                        (job.at("method").get<std::string>().starts_with("ctc_")
                             ? "/asr"
                             : "/adapter")));
            stage["result"]["artifact_relative_path"] =
                std::filesystem::path(
                    stage["result"]["model_path"].get<std::string>())
                    .lexically_relative(
                        job.at("output_root").get<std::string>())
                    .string();
            stage["result"]["node_name"] = job.at("node_name");
            stage["result"]["base_model_path"] = job.at("training_config").value(
                "encoder_base_model_path", job.at("base_model_path"));
            stage["result"]["reader_training_config"] = job.at("training_config").value(
                "reader_training_config", job.at("training_config"));
            stage["result"]["training_method"] = job.at("method");
            stage["result"]["source_job_id"] = job.at("id");
            stage["result"]["model_id"] = job.value("model_id", std::string{});
          }
          if (type == "cache") {
            stage["result"]["feature_cache_path"] = job.at("output_root");
            stage["result"]["node_name"] = job.at("node_name");
          }
          if (type == "evaluate" || type == "device" || type == "calibrate") {
            stage["result"]["dataset_manifest_sha256"] =
                job["training_config"]["dataset_artifact"]["manifest_sha256"];
            stage["result"]["split"] = Settings(block).at("split");
            stage["result"]["evaluated_model_result_id"] = job.at("training_config").value("evaluation_model_result_id", std::string{});
            stage["result"]["node_name"] = job.at("node_name");
          }
        }
      }
    }
    if (Active(projected.value("status", std::string{})) &&
        raw.value("next_progress_at", Now() + 3600) <= Now()) {
      std::string message =
          "Hourly review: " + projected.value("phase", std::string("running"));
      for (const auto &stage : projected.at("stages")) {
        if (stage.value("status", std::string{}) != "running" ||
            !stage.contains("job_id"))
          continue;
        const auto detail =
            GetJob(TrainingCaller::Component("training.workflow"), db_path,
                   stage.at("job_id"))
                .payload.value("job", Json::object());
        message += " · " + stage.value("label", std::string{});
        if (detail.contains("latest_metrics"))
          message += " · metrics " + detail.at("latest_metrics").dump();
      }
      db.Event(raw, "hourly:" + std::to_string(Now() / 3600), "progress",
               "info", message);
      raw["next_progress_at"] = Now() + 3600;
    }
    budget = TrainingWorkflowBudget(store, raw);
    if (!db.SaveRun(record, raw))
      continue;
    std::string expected_payload = raw.dump();
    if (raw.value("control", std::string("running")) != "running")
      continue;
    for (auto &stage : raw["stages"]) {
      if (stage.value("manual_status", std::string("pending")) != "pending")
        continue;
      const auto &block = *std::find_if(
          raw["graph"]["nodes"].begin(), raw["graph"]["nodes"].end(),
          [&](const Json &b) { return b.at("id") == stage.at("key"); });
      const auto type = block.at("type").get<std::string>();
      const auto attempt = stage.value("attempt", 0);
      const auto jid = raw.at("id").get<std::string>() + "-" +
                       stage.at("key").get<std::string>() + "-" +
                       std::to_string(attempt);
      if (!stage["job_ids"].empty() && stage["job_ids"].back() == jid) {
        auto job = store.LoadModelTrainingJob(jid);
        if (job) {
          if (Active(job->status)) {
            const auto config = Json::parse(job->training_config_json);
            const auto peer = LoraPeer(config);
            std::vector<std::string> workers{job->node_name};
            if (!peer.empty())
              workers.push_back(peer);
            if (const auto placement = ReadTrainingPlacement(config))
              for (std::size_t index = 1; index < placement->workers.size(); ++index)
                workers.push_back(placement->workers[index].node_name);
            for (const auto &node : workers) {
              const auto host = store.LoadRegisteredHost(node);
              if (host && host->session_state != "connected")
                db.Event(raw, "offline:" + job->id + ":" + node,
                         "action_required", "warning",
                         "The selected worker " + node +
                             " is disconnected. Restore its connection or "
                             "reconcile the original execution before retrying.");
            }
            if (job->status == "queued" &&
                !LatestTrainingAssignment(store, job->node_name, job->id)) {
              try {
                EnsureWorkflowAssignment(store, *job, artifacts_root);
              } catch (const std::exception &error) {
                stage["resource_wait"] = {{"type", "worker_connection"},
                                          {"message", error.what()}};
              }
            }
            continue;
          }
          if (job->status != "completed") {
            stage["manual_status"] = job->status;
            stage["error_message"] = job->error_message;
            continue;
          }
        }
      }
      bool ready = true, skip = false;
      const auto input_ports = Definition(type, TrainingStageExecutors(raw, block.at("id"))).at("inputs");
      for (const auto &e : raw["graph"]["edges"])
        if (e.at("target") == block.at("id")) {
          const auto upstream = std::find_if(
              raw["stages"].begin(), raw["stages"].end(),
              [&](const Json &v) { return v.at("key") == e.at("source"); });
          const auto state =
              upstream->value("manual_status", std::string("pending"));
          ready &= state == "completed" || state == "skipped";
          const auto port = std::find_if(input_ports.begin(), input_ports.end(), [&](const Json &value) {
            return value.at("key") == e.at("targetHandle");
          });
          const bool accepts_skipped = port != input_ports.end() && port->value("allow_skipped", false);
          skip |= !accepts_skipped && (state == "skipped" || upstream->value("branch_skipped", false));
        }
      if (!ready)
        continue;
      if (skip) {
        stage["manual_status"] = "skipped";
        continue;
      }
      try {
        auto input = Inputs(store, raw, block);
        auto settings =
            Settings(block, TrainingStageExecutors(raw, block.at("id")));
        Json result;
        if (type.starts_with("runtime.")) {
          const auto binding = TrainingExecutorOperation(TrainingStageExecutors(raw, block.at("id")), type);
          if (binding.at("executor").contains("controller_check")) {
            const auto target = binding.at("executor").at("controller_check");
            const auto operation = binding.at("operation");
            const Json spec = {{"run_id", raw.at("id")}, {"stage_id", stage.at("key")},
                {"attempt", stage.value("attempt", 0)},
                {"budget_id", raw.at("experiment_budget_id")}, {"run_limit_hours", raw.at("budget").at("limit_hours")},
                {"controller_fingerprint", target.at("fingerprint")}, {"executor", target.at("executor")},
                {"operation", operation.at("id")}, {"check_action", operation.at("check_action")},
                {"image", binding.at("executor").at("image")}, {"platform", target.at("platform")},
                {"node_name", settings.at("node_name")}, {"gpu_ids", settings.at("gpu_ids")},
                {"maximum_gpu_ms", static_cast<std::int64_t>(std::floor(std::min(
                     raw.at("budget").at("limit_hours").get<double>() * 3600000,
                     target.at("max_gpu_ms").get<double>())))},
                {"name", stage.at("label")}, {"parameters", TrainingExecutorParameters(operation, settings.at("parameters"))},
                {"inputs", ControllerCheckInputReferences(input)}};
            if (stage.contains("controller_check_spec") && stage.at("controller_check_spec") != spec)
              throw std::invalid_argument("Start a new check attempt to change "
                                          "its recorded inputs or limits.");
            stage["controller_check_spec"] = spec;
            auto saved = store.LoadModelTrainingRun(raw.at("id"));
            if (!saved || saved->payload_json != expected_payload || !db.SaveRun(*saved, raw)) break;
            expected_payload = raw.dump();
            db.Renew();
            const auto status = TrainingControllerChecks(db_path, artifacts_root).Dispatch(spec);
            stage["controller_check"] = status;
            stage.erase("recovery_pending"); stage.erase("resource_wait"); stage.erase("budget_wait");
            const auto state = status.at("state").get<std::string>();
            if (state == "completed") {
              const auto report = status.at("report");
              const auto outputs = report.at("outputs");
              for (const auto &port : operation.at("outputs"))
                if (!outputs.contains(port.at("key").get<std::string>()) ||
                    outputs.at(port.at("key").get<std::string>()).value("kind", std::string{}) != "report")
                  throw std::invalid_argument("The target check returned no matching typed report.");
              stage["result"] = report;
              for (auto &output : stage["result"]["outputs"])
                output["controller_fingerprint"] = target.at("fingerprint");
              stage["manual_status"] = "completed";
              stage["error_message"] = "";
            } else if (state == "failed" || state == "stopped") {
              stage["manual_status"] = state;
              stage["error_message"] = status.value("error_message", std::string{});
            }
            continue;
          }
        }
        if (type == "model") {
          const auto path = settings.value("model_path", std::string{});
          if (!std::filesystem::path(path).is_absolute())
            throw std::invalid_argument(
                "Select a model location with an absolute path.");
          result = {{"model_id", settings.at("model_id")},
                    {"model_path", path}};
          if (!settings.value("source_job_id", std::string{}).empty()) {
            const auto source =
                store.LoadModelTrainingJob(settings.at("source_job_id"));
            if (!source || !CompletedModelOutput(source->status, JobReport(store, source->id)) ||
                (source->method != "ctc_head" && source->method != "ctc_lora" &&
                 source->method != "ctc_calibrate"))
              throw std::invalid_argument(
                  "Select a completed speech training output.");
            const auto report = JobReport(store, source->id);
            for (const auto *key : {"complete", "model_size_bytes", "quantization", "evaluation", "original_evaluation", "calibration", "requires_calibration",
                                    "storage_publication", "artifact_relative_path"})
              if (report.contains(key))
                result[key] = report.at(key);
            result["source_job_id"] = source->id;
            if (!report.contains("artifact_path"))
              throw std::invalid_argument(
                  "The selected reader has no exported model.");
            result["model_path"] = report.at("artifact_path");
            const auto source_config = Json::parse(source->training_config_json);
            if (source->method == "ctc_calibrate") {
              result["split"] = source_config.value("split", std::string("validation"));
              result["dataset_manifest_sha256"] = source_config.at("dataset_artifact").at("manifest_sha256");
            }
            result["base_model_path"] = source_config.value(
                "encoder_base_model_path", Json(source->base_model_path));
            result["reader_training_config"] = source_config.value(
                "reader_training_config", source_config);
            result["node_name"] = source->node_name;
            result["artifact_type"] = "asr";
          }
          if (settings.contains("node_name") &&
              !settings["node_name"].get<std::string>().empty())
            result["node_name"] = settings["node_name"];
        } else if (type == "artifact") {
          result = TrainingArtifact(store, settings.at("artifact_id"));
        } else if (type == "select_result") {
          const auto selection = input.at("selection");
          if (!selection.value("complete", false) || !selection.value("passed", false))
            throw std::invalid_argument("Connect a complete eligible trial selection.");
          const auto source = selection.at("source_stage_id").get<std::string>();
          const auto completed =
              std::find_if(raw.at("stages").begin(), raw.at("stages").end(),
                           [&](const Json &entry) {
                             return entry.at("key") == source &&
                                    entry.value("manual_status",
                                                std::string{}) == "completed";
                           });
          if (completed == raw.at("stages").end())
            throw std::invalid_argument(
                "The selected candidate is not completed in this run.");
          result = WorkflowOutput(
              store, raw, *completed,
              selection.value("source_handle", std::string("output")));
          if (result.at("workflow_result_id") !=
              selection.at("source_result_id"))
            throw std::invalid_argument(
                "The selected candidate changed after its measured trial.");
          result["trial_selection"] = selection;
        } else if (type == "cleanup_artifacts") {
          if (!settings.value("enabled", true)) {
            stage["manual_status"] = "skipped";
            stage["result"] = {{"kind", "report"}, {"complete", true}, {"skipped", true}};
            continue;
          }
          TrainingArtifactCleanup cleanup(store);
          const auto keep = input.at("keep").at("sha256").get<std::string>();
          if (settings.value("execute", false) && stage.contains("cleanup_plan_id")) {
            stage["cleanup_progress"] = cleanup.Enqueue(stage.at("cleanup_plan_id"), raw.value("operator", Json::object()).value("user_id", 0), raw.value("mcp_key_id", std::string{}));
            stage["manual_status"] = "running";
            continue;
          }
          const auto preview = cleanup.Plan(raw, keep, raw.value("operator", Json::object()).value("user_id", 0), raw.value("mcp_key_id", std::string{}));
          if (!settings.value("execute", false)) {
            result = preview; result["kind"] = "report";
          } else {
            stage["cleanup_plan_id"] = preview.at("plan").at("id");
            auto current = store.LoadModelTrainingRun(raw.at("id"));
            if (!current || current->payload_json != expected_payload) break;
            db.Renew();
            if (!db.SaveRun(*current, raw)) break;
            expected_payload = raw.dump();
            stage["cleanup_progress"] = cleanup.Enqueue(stage.at("cleanup_plan_id"), raw.value("operator", Json::object()).value("user_id", 0), raw.value("mcp_key_id", std::string{}));
            stage["manual_status"] = "running";
            continue;
          }
        } else if (type == "release_workspaces") {
          if (!settings.value("enabled", true)) {
            stage["manual_status"] = "skipped";
            stage["result"] = {
                {"kind", "report"}, {"complete", true}, {"skipped", true}};
            continue;
          }
          const auto options = settings.at("options");
          const auto source_id = options.value("source_run", std::string{});
          Json source = raw;
          if (!source_id.empty() &&
              source_id != raw.at("id").get<std::string>()) {
            const auto saved = store.LoadModelTrainingRun(source_id);
            if (!saved ||
                !FinishedReleaseSource(BuildRunPayload(store, *saved, true)))
              throw std::invalid_argument(
                  "Select a finished Training run with no active actions.");
            source = Json::parse(saved->payload_json);
          }
          if (!stage.contains("workspace_releases"))
            stage["workspace_releases"] = Json::array();
          Json retained = Json::array();
          std::set<std::string> jobs;
          for (const auto &action : source.at("stages")) {
            if (action.value("reused", false))
              continue;
            for (const auto &id : action.at("job_ids"))
              jobs.insert(id);
          }
          TrainingArtifacts artifacts(store);
          for (const auto &job_id : jobs) {
            const auto job = store.LoadModelTrainingJob(job_id);
            if (!job)
              throw std::invalid_argument("Source Training job " + job_id +
                                          " is unavailable.");
            const auto config = Json::parse(job->training_config_json);
            if (!artifacts.CanRetireWorkspace(job_id) ||
                !config.contains("executor_manifest") ||
                config.value("storage_publication", Json::object())
                        .value("format", std::string{}) != "files-v2") {
              retained.push_back(
                  {{"job_id", job_id},
                   {"status", job->status},
                   {"reason", "Keep unfinished attempts and work without "
                              "checked file publication."}});
              continue;
            }
            const auto host = store.LoadRegisteredHost(job->node_name);
            if (!host || Json::parse(host->capabilities_json)
                                 .value("runtime_capabilities", Json::object())
                                 .value("training_workspace_release", 0) != 1)
              throw std::invalid_argument(
                  "Update worker " + job->node_name +
                  " to support checked workspace release.");
            if (std::none_of(stage.at("workspace_releases").begin(),
                             stage.at("workspace_releases").end(),
                             [&](const Json &plan) {
                               return plan.at("job_id") == job_id;
                             })) {
              db.Renew();
              try {
                stage["workspace_releases"].push_back(
                    artifacts.RetireWorkspace(job_id, db.lease));
              } catch (const std::invalid_argument &error) {
                retained.push_back({{"job_id", job_id},
                                    {"status", job->status},
                                    {"reason", error.what()}});
              }
            }
          }
          stage["retained_workspaces"] = retained;
          stage.erase("recovery_pending");
          if (!stage.contains("release_progress"))
            stage["release_progress"] = {
                {"completed", 0},
                {"total", stage.at("workspace_releases").size()},
                {"retained", retained.size()}};
          // Keep the intended release plans before the worker can delete any
          // files. Stop and recovery can then find every child assignment.
          auto current = store.LoadModelTrainingRun(raw.at("id"));
          if (!current || current->payload_json != expected_payload ||
              Json::parse(current->payload_json)
                      .value("control", std::string{}) != "running")
            break;
          db.Renew();
          if (!db.SaveRun(*current, raw))
            break;
          expected_payload = raw.dump();
          Json receipts = Json::array();
          std::size_t completed = 0;
          for (const auto &plan : stage.at("workspace_releases")) {
            db.Renew();
            const auto job_id = plan.at("job_id").get<std::string>();
            std::optional<HostAssignment> prior;
            bool saved_receipt = false;
            for (const auto &assignment : store.LoadHostAssignments(
                     plan.at("node_name").get<std::string>(), std::nullopt,
                     "training-release:" + raw.at("id").get<std::string>() +
                         ":" + job_id)) {
              if (assignment.assignment_type !=
                  "model-training-workspace-release")
                continue;
              const auto desired = Json::parse(assignment.desired_state_json);
              if (desired.at("plan") != plan)
                continue;
              const auto progress =
                  Json::parse(assignment.progress_json, nullptr, false);
              if (assignment.status == HostAssignmentStatus::Applied &&
                  progress.is_object() &&
                  progress.contains("workspace_release")) {
                const auto receipt = progress.at("workspace_release");
                TrainingArtifacts(store).ConfirmWorkspaceRelease(
                    job_id, receipt, assignment.id);
                receipts.push_back(receipt);
                saved_receipt = true;
                break;
              }
              if (assignment.desired_generation ==
                      stage.value("attempt", 0) + 1 &&
                  (!prior || assignment.id > prior->id))
                prior = assignment;
            }
            if (saved_receipt) {
              ++completed;
              continue;
            }
            if (prior && (prior->status == HostAssignmentStatus::Failed ||
                          prior->status == HostAssignmentStatus::Superseded))
              throw std::runtime_error(
                  prior->status_message.empty()
                      ? "Workspace release stopped. Retry after its reported "
                        "cause is resolved."
                      : prior->status_message);
            if (!prior) {
              HostAssignment assignment;
              assignment.node_name = plan.at("node_name");
              assignment.plane_name =
                  "training-release:" + raw.at("id").get<std::string>() + ":" +
                  job_id;
              assignment.assignment_type = "model-training-workspace-release";
              assignment.desired_generation = stage.value("attempt", 0) + 1;
              // Use the standard bounded retry policy. The checked release
              // journal makes the same plan safe to resume after a lost claim.
              assignment.desired_state_json =
                  Json{{"plan", plan},
                       {"owner_run_id", raw.at("id")}}
                      .dump();
              store.EnsureHostAssignment(assignment);
            }
          }
          stage["release_progress"] = {
              {"completed", completed},
              {"total", stage.at("workspace_releases").size()},
              {"retained", retained.size()}};
          if (completed != stage.at("workspace_releases").size())
            continue;
          result = {{"kind", "report"},
                    {"complete", true},
                    {"released_workspaces", completed},
                    {"retained_workspaces", retained},
                    {"receipts", receipts}};
          stage.erase("recovery_pending");
        } else if (type == "register_model") {
          result = input.at("model");
          const auto checks = input.at("checks");
          if (settings.value("name", std::string{}).empty())
            throw std::invalid_argument(
                "Enter a model name for Model Library.");
          if (result.value("sha256", std::string{}).empty())
            throw std::invalid_argument(
                "The model package needs a checked file identity.");
          if (result.value("storage_publication", Json::object())
                  .value("status", std::string{}) != "verified")
            throw std::invalid_argument(
                "Verify the model archive on storage before registering it.");
          result["model_path"] = result.at("path");
          result["library_name"] = settings.at("name");
          result["library_run_id"] = raw.at("id");
          result["artifact_type"] = "model";
          result["acceptance"] =
              TrainingModelAcceptance(result, Json::array({checks}));
        } else if (type == "dataset") {
          const auto source = store.LoadModelTrainingJob(settings.at("job_id"));
          if (!source || source->status != "completed")
            throw std::invalid_argument(
                "Dataset preparation is not completed.");
          result = ArtifactDataset(JobReport(store, source->id));
        } else if (type == "condition") {
          result = input.at("report");
          auto value = PointerValue(result, settings.at("metric"));
          const auto comparison = settings.at("operator").get<std::string>();
          const bool boolean = comparison == "is_true" || comparison == "is_false";
          if ((boolean && !value.is_boolean()) || (!boolean && !value.is_number()))
            throw std::invalid_argument(
                "The connected result has no matching measured value at " +
                settings.at("metric").get<std::string>() +
                ". Select a numeric metric or an explicit boolean check.");
          const bool passed =
              boolean ? value.get<bool>() == (comparison == "is_true")
              : comparison == "lte"
                  ? value.get<double>() <= settings.at("target").get<double>()
                  : value.get<double>() >= settings.at("target").get<double>();
          result["goal"] = {{"passed", passed},
                            {"metric", settings.at("metric")},
                            {"target", boolean ? Json(comparison == "is_true") : settings.at("target")},
                            {"actual", value}};
          stage["branch_skipped"] =
              passed != (settings.at("continue_when") == "passed");
          if (!passed && settings.value("purpose", "quality") == "quality")
            db.Event(raw, "goal:" + stage.at("key").get<std::string>(),
                     "goal_not_met", "warning",
                     "A declared quality goal was not met.");
        } else if (type == "select_model") {
          const auto &candidate = input.at("candidate"),
                     &baseline = input.at("baseline");
          if (!candidate.contains("dataset_manifest_sha256") ||
              candidate.at("dataset_manifest_sha256") !=
                  baseline.at("dataset_manifest_sha256") ||
              candidate.value("split", std::string{}) != "validation" ||
              baseline.value("split", std::string{}) != "validation")
            throw std::invalid_argument(
                "Select readers calibrated on the same development dataset.");
          const double a = candidate.at("evaluation").at("hard_wer");
          const double b = baseline.at("evaluation").at("hard_wer");
          if (!std::isfinite(a) || !std::isfinite(b))
            throw std::invalid_argument("Development scores must be finite.");
          result = candidate.at("calibration").value("eligible", false) && a < b
                       ? candidate
                       : baseline;
          const double reference = baseline.value("reference_hard_wer", b);
          result["reference_hard_wer"] = reference;
          result["selection"] = {
              {"relative_improvement", reference > 0 ?
                  (reference - result.at("evaluation").at("hard_wer").get<double>()) / reference : 0},
              {"candidate_hard_wer", a},
              {"baseline_hard_wer", b},
              {"candidate_selected",
               a < b && candidate.at("calibration").value("eligible", false)}};
          const double target = settings.value("desired_wer_reduction_percent", 0.0);
          if (target > 0) {
            const double actual = result.at("selection").at("relative_improvement").get<double>() * 100;
            result["goal"] = {{"passed", actual >= target}, {"metric", "relative_wer_reduction_percent"},
                              {"target", target}, {"actual", actual}};
            if (actual < target)
              db.Event(raw, "goal:" + stage.at("key").get<std::string>(), "goal_not_met", "warning",
                       "The selected reader did not meet the desired "
                       "development WER reduction.");
          }
        } else if (type == "model_report") {
          result = TrainingModelReport(input.at("model"), input.at("checks"));
          result["model"]["name"] = raw.value("output_name", std::string{});
        } else if (type == "compare") {
          const auto a = input.at("candidate"), b = input.at("baseline");
          if (a.value("dataset_manifest_sha256", std::string{}) !=
                  b.value("dataset_manifest_sha256", std::string{}) ||
              a.value("split", std::string{}) !=
                  b.value("split", std::string{}))
            throw std::invalid_argument(
                "Compare results from the same dataset version and split.");
          const auto va = PointerValue(a, settings.at("metric")),
                     vb = PointerValue(b, settings.at("metric"));
          if (!va.is_number() || !vb.is_number())
            throw std::invalid_argument("The comparison metric is missing.");
          result = a;
          result["comparison"] = {
              {"metric", settings.at("metric")},
              {"candidate", va},
              {"baseline", vb},
              {"difference", va.get<double>() - vb.get<double>()},
              {"latency_comparable", a.value("node_name", std::string{}) ==
                                         b.value("node_name", std::string{})}};
        } else if (type == "publish") {
          result = input.at("model");
          Json checks = Json::array();
          if (result.value("storage_publication", Json::object())
                  .value("status", std::string{}) != "verified")
            throw std::invalid_argument(
                "The model output has not been verified on storage. Retry its "
                "publication first.");
          if (result["storage_publication"].at("node_name") !=
              settings.at("storage_node"))
            throw std::invalid_argument(
                "Select the storage node that holds the verified output.");
          for (const auto *port : {"check", "additional_check"}) {
            if (!input.contains(port)) continue;
            const auto &check = input.at(port);
            const bool complete = check.value("complete", check.value("evaluation", Json::object()).value("complete", false));
            if (!complete ||
                check.value("evaluated_model_result_id", std::string{})
                    .empty() ||
                check.at("evaluated_model_result_id") !=
                    result.at("workflow_result_id"))
              throw std::invalid_argument(
                  "Connect a complete check for this exact selected model.");
            if (check.value("model_size_bytes", std::uint64_t{0}) > 0)
              result["model_size_bytes"] = check.at("model_size_bytes");
            if (!check.value("quantization", std::string{}).empty())
              result["quantization"] = check.at("quantization");
            result["publication_checks"][port] = check;
            checks.push_back(check);
          }
          if (settings.contains("max_test_wer"))
            result["max_test_wer"] = settings.at("max_test_wer");
          result["acceptance"] = TrainingModelAcceptance(result, checks);
          result["library_name"] = settings.at("name");
          result["library_run_id"] = raw.at("id");
        } else {
          if (type == "cache" &&
              !settings.value("reuse_job_id", std::string{}).empty()) {
            const auto cached =
                store.LoadModelTrainingJob(settings.at("reuse_job_id"));
            if (!cached || cached->method != "ctc_cache" ||
                cached->status != "completed")
              throw std::invalid_argument("Select a completed feature cache.");
            const auto cfg = Json::parse(cached->training_config_json);
            const auto expected = input.at("dataset")
                                      .at("dataset_artifact")
                                      .at("manifest_sha256");
            if (cached->node_name !=
                    settings.at("node_name").get<std::string>() ||
                cached->base_model_path !=
                    input.at("model")
                        .value("base_model_path",
                               input.at("model").at("model_path"))
                        .get<std::string>() ||
                cfg.value("dataset_artifact", Json::object())
                        .value("manifest_sha256", std::string{}) !=
                    expected.get<std::string>() ||
                cfg.value("audio_feature_layer", std::string("projected")) !=
                    settings.at("audio_feature_layer").get<std::string>())
              throw std::invalid_argument("The cache must match this model, "
                                          "dataset, feature layer and node.");
            result = JobReport(store, cached->id);
            if (!result.value("complete", false))
              throw std::invalid_argument(
                  "The selected feature cache is incomplete.");
            result["feature_cache_path"] = cached->output_root;
            result["node_name"] = cached->node_name;
            stage["result"] = result;
            stage["reused"] = true;
            stage["job_ids"] = Json::array({cached->id});
            stage["manual_status"] = "completed";
            continue;
          }
          auto job = MakeJob(store, raw, block, input, jid);
          if (settings.value("reuse_checked_results", true)) {
            if (const auto reused = FindReusableTrainingReport(store, raw, job)) {
              stage["result"] = reused->at("report");
              stage["reused"] = true;
              stage["report_reuse"] = {{"source_run_id", reused->at("run_id")},
                                         {"source_job_id", reused->at("job_id")},
                                         {"gpu_hours", 0}};
              stage["job_ids"] = Json::array({reused->at("job_id")});
              stage["manual_status"] = "completed";
              continue;
            }
          }
          // A node cannot run two Training jobs on the same GPU. Keep the
          // dependent block pending instead of failing it inside hostd.
          const auto selected_gpus = settings.value("gpu_ids", Json::array());
          const auto primary = settings.value("node_name", std::string{});
          const auto peer = LoraPeer(settings);
          const auto placement = ReadTrainingPlacement(settings);
          const auto devices_by_node = [](const std::string &node, const Json &configuration) {
            std::map<std::string, Json> devices;
            if (const auto group = ReadTrainingPlacement(configuration)) {
              for (const auto &worker : group->workers)
                devices.emplace(worker.node_name, worker.gpu_ids);
            } else {
              devices.emplace(node, configuration.value("gpu_ids", Json::array()));
              const auto other = LoraPeer(configuration);
              if (!other.empty())
                devices.emplace(other, Json::array({configuration.value("lora_peer_gpu",
                                                                        std::string("0"))}));
            }
            return devices;
          };
          const auto requested_devices = devices_by_node(primary, settings);
          const auto active_jobs = ActiveTrainingJobs(store);
          bool busy = false;
          for (const auto &active_job : active_jobs) {
            if (active_job.id == jid || !Active(active_job.status))
              continue;
            const auto running = Json::parse(active_job.training_config_json);
            const auto running_peer = LoraPeer(running);
            if (placement || ReadTrainingPlacement(running)) {
              const auto used = devices_by_node(active_job.node_name, running);
              for (const auto &[node, devices] : requested_devices)
                if (const auto match = used.find(node); match != used.end())
                  for (const auto &device : devices)
                    busy |= std::find(match->second.begin(), match->second.end(), device) != match->second.end();
              continue;
            }
            if (!peer.empty() && (active_job.node_name == peer ||
                                 running_peer == primary || running_peer == peer))
              busy = true;
            if (!running_peer.empty() && running_peer == primary)
              busy = true;
            if (active_job.node_name == primary) {
              const auto devices = running.value("gpu_ids", Json::array());
              for (const auto &gpu : selected_gpus)
                busy |= std::find(devices.begin(), devices.end(), gpu) != devices.end();
            }
          }
          if (busy) {
            stage["resource_wait"] = {
                {"type", "gpu_busy"},
                {"node_name", settings.at("node_name")},
                {"gpu_ids", selected_gpus},
                {"message", "Waiting for the requested GPUs on " +
                                settings.at("node_name").get<std::string>() +
                                (peer.empty() ? "" : " or " + peer) +
                                ". This action will continue automatically."}};
            db.Event(raw, "gpu:" + jid, "resource_wait", "info",
                     stage.at("resource_wait").at("message"));
            continue;
          }
          const auto capacity_wait = StorageCapacityWait(store, job, active_jobs);
          if (!capacity_wait.empty()) {
            stage["resource_wait"] = capacity_wait;
            db.Event(raw, "storage:" + jid, "resource_wait", "info",
                     capacity_wait.at("message"));
            continue;
          }
          stage.erase("resource_wait");
          auto &config = job["training_config"];
          if (placement) {
            config.erase("training_resume_job_id");
            config.erase("training_resume_step");
          }
          if (!stage["job_ids"].empty()) {
            const auto prior =
                store.LoadModelTrainingJob(stage["job_ids"].back());
            if (prior && prior->id != jid &&
                prior->node_name == job.at("node_name").get<std::string>() &&
                !Active(prior->status) &&
                TrainingArtifacts(store)
                    .WorkspaceReleaseState(prior->id)
                    .empty()) {
              config["previous_output_root"] = prior->output_root;
              if (!peer.empty() && stage.value("resume_lora_job_id", std::string{}) == prior->id)
                config["resume_from_checkpoint"] = true;
              if (placement && stage.value("resume_training_job_id", std::string{}) == prior->id) {
                const auto old = Json::parse(prior->training_config_json);
                if (old.at("training_placement") != config.at("training_placement") ||
                    prior->base_model_path != job.at("base_model_path").get_ref<const std::string &>() ||
                    prior->dataset_source != job.at("dataset_source").get_ref<const std::string &>())
                  throw std::invalid_argument("Keep the saved training placement, model and data for continuation.");
                const auto checkpoint = SelectTrainingGroupCheckpoint(store, *prior, *placement);
                if (!checkpoint)
                  throw std::invalid_argument("No compatible retained checkpoint is available on all training workers.");
                config["resume_from_checkpoint"] = true;
                config["training_resume_job_id"] = prior->id;
                if (checkpoint->joint_step)
                  config["training_resume_step"] = *checkpoint->joint_step;
              }
              if (type == "calibrate")
                config["calibration_resume_root"] = prior->output_root;
            }
          }
          if ((stage.contains("resume_lora_job_id") || stage.contains("resume_training_job_id")) &&
              !config.value("resume_from_checkpoint", false))
            throw std::invalid_argument("Keep the primary LoRA worker and its retained checkpoint.");
          if (stage.contains("training_image") && peer.empty() && !placement)
            config["training_image"] = stage.at("training_image");
          const auto count = placement ? static_cast<std::size_t>(placement->world_size)
                                       : config.value("gpu_ids", Json::array()).size() +
                                             (peer.empty() ? 0 : 1);
          if ((placement || !peer.empty()) && raw.value("execution_contract_version", 0) != 2)
            throw std::invalid_argument("Start a new run to reserve all training workers.");
          const bool timed = config.at("completion_policy") == "training_limit";
          double allowance =
              timed
                  ? count * config.at("max_runtime_seconds").get<double>() / 3600
                  : (count ? budget.at("remaining_hours").get<double>() : 0.0);
          const double requested_allowance = allowance;
          const auto reservation_key =
              raw.at("id").get<std::string>() + "/" + jid;
          const auto previous_reservation =
              raw.value("execution_contract_version", 0) == 2
                  ? ledger.FindReservation(reservation_key)
                  : std::nullopt;
          std::int64_t available_gpu_ms = 0;
          if (count && raw.value("execution_contract_version", 0) == 2 &&
              !previous_reservation) {
            const auto run_id = raw.at("id").get<std::string>();
            const double run_limit = raw.at("budget").at("limit_hours");
            available_gpu_ms = timed
                ? ledger.RunUsage(run_id, run_limit)
                      .at("remaining_gpu_ms").get<std::int64_t>()
                : ledger.AvailableForRun(raw.at("experiment_budget_id"),
                                         run_id, run_limit);
          }
          if (previous_reservation) {
            if (previous_reservation->at("state") != "queued")
              throw TrainingBudgetConflict(
                  "The previous GPU reservation cannot dispatch again. Create "
                  "a new block attempt.");
            const auto scale = placement
                                   ? static_cast<double>(count) /
                                         placement->workers.front().gpu_ids.size()
                                   : (peer.empty() ? 1.0 : 2.0);
            allowance = previous_reservation->at("maximum_gpu_ms").get<double>() *
                        scale / 3600000;
          }
          if (count) {
            double left = budget["remaining_hours"].get<double>();
            if (previous_reservation)
              left = allowance;
            else if (raw.value("execution_contract_version", 0) == 2)
              left = double(available_gpu_ms) / 3600000;
            if (left <= .0001 && budget.value("reserved_hours", 0.0) > 0) {
              stage["resource_wait"] = {
                  {"type", "gpu_reservation"},
                  {"message",
                   "Waiting for active GPU work to return its unused budget."}};
              continue;
            }
            if (left <= .0001)
              throw TrainingBudgetConflict(
                  "No unreserved GPU budget is available. "
                  "Wait for active work to release its reservation, "
                  "or review the experiment limit.");
            allowance = std::min(allowance, left);
            const double deadline = allowance * 3600 / count;
            if (deadline <= 10)
              throw std::invalid_argument("At least ten seconds of GPU time "
                                          "must remain to start this action.");
            config["workflow_deadline_seconds"] = deadline;
            if (timed)
              config["max_runtime_seconds"] = config.contains("executor_manifest")
                  ? deadline : deadline - std::min(30.0, deadline / 2);
            config["workflow_reserved_hours"] = allowance;
            config["workflow_limit_reason"] =
                !timed || allowance + 1e-12 < requested_allowance ? "gpu_budget" : "time_limit";
          }
          if (raw.value("execution_contract_version", 0) == 2 && count &&
              !config.value("dry_run", false)) {
            const auto host = store.LoadRegisteredHost(job.at("node_name"));
            if (!host || Json::parse(host->capabilities_json)
                                 .value("runtime_capabilities", Json::object())
                                 .value("training_budget", 0) != 1)
              throw std::invalid_argument(
                  "Update the selected worker to enforce shared GPU leases.");
            const auto group =
                raw.at("experiment_budget_id").get<std::string>();
            const auto limit = std::min(static_cast<std::int64_t>(
                                            std::ceil(allowance * 3600000)),
                                        available_gpu_ms);
            const auto maximum = previous_reservation
                                     ? previous_reservation->at("maximum_gpu_ms").get<std::int64_t>()
                                     : limit / (peer.empty() ? 1 : 2);
            if (placement) {
              for (const auto &worker : placement->workers)
                (void)TrainingWorkerCapabilities(
                    store, worker.node_name, TrainingPlacementNeedsTls(*placement));
              const auto per_device = previous_reservation
                  ? previous_reservation->at("maximum_gpu_ms").get<std::int64_t>() /
                        static_cast<std::int64_t>(placement->workers.front().gpu_ids.size())
                  : limit / static_cast<std::int64_t>(count);
              const auto leases = ledger.ReserveGroup(
                  group, reservation_key, raw.at("id"), jid,
                  GroupLeaseMembers(*placement), per_device);
              if (std::any_of(leases.begin(), leases.end(), [](const auto &lease) {
                    return lease.at("state") != "queued";
                  }))
                throw TrainingBudgetConflict(
                    "The group reservations cannot dispatch again. Create a new block attempt.");
              SetGroupLeases(config, group, leases);
            } else if (peer.empty()) {
              const auto lease = ledger.Reserve(
                  group, reservation_key, raw.at("id"), jid, job.at("node_name"),
                  count, maximum);
              config["gpu_lease_id"] = lease.at("id");
            } else {
              if (LoraHostCapabilities(store, peer).at("runtime_capabilities")
                      .value("training_budget", 0) != 1)
                throw std::invalid_argument("Update the second worker to enforce shared GPU leases.");
              const auto leases = ledger.ReserveLoraPair(
                  group, reservation_key, raw.at("id"), jid, job.at("node_name"),
                  peer, maximum);
              if (leases[0].at("state") != "queued" || leases[1].at("state") != "queued")
                throw TrainingBudgetConflict(
                    "The paired reservations cannot dispatch again. Create a new block attempt.");
              config["gpu_lease_id"] = leases[0].at("id");
              config["lora_peer_gpu_lease_id"] = leases[1].at("id");
            }
            config["experiment_budget_id"] = group;
            config["execution_contract_version"] = 2;
          }
          stage.erase("budget_wait");
          // Persist the intended attempt before dispatch; retry uses the same
          // job identity.
          if (stage["job_ids"].empty() || stage["job_ids"].back() != jid)
            stage["job_ids"].push_back(jid);
          auto current = store.LoadModelTrainingRun(raw.at("id"));
          if (!current || current->payload_json != expected_payload ||
              Json::parse(current->payload_json)
                      .value("control", std::string{}) != "running")
            break;
          if (!previous_reservation) {
            budget["reserved_hours"] =
                budget["reserved_hours"].get<double>() + allowance;
            budget["remaining_hours"] =
                budget["remaining_hours"].get<double>() - allowance;
          }
          db.Renew();
          if (!db.SaveRun(*current, raw))
            break;
          expected_payload = raw.dump();
          if (!store.LoadModelTrainingJob(jid)) {
            const auto response =
                CreateJob(TrainingCaller::Component("training.workflow"), db_path,
                          artifacts_root, job);
            if (response.outcome != ServiceOutcome::Accepted) {
              throw std::runtime_error(
                  FailureMessage(response, "Unable to dispatch training block."));
            }
          } else {
            EnsureWorkflowAssignment(store, *store.LoadModelTrainingJob(jid),
                                     artifacts_root);
          }
          stage.erase("recovery_pending");
          stage.erase("resume_lora_job_id");
          stage.erase("resume_training_job_id");
          continue;
        }
        stage["result"] = result;
        stage["manual_status"] = "completed";
        stage.erase("recovery_pending");
      } catch (const TrainingControllerUnavailable &e) {
        stage["resource_wait"] = {{"message", e.what()}, {"type", "controller_connection"}};
      } catch (const TrainingBudgetConflict &e) {
        stage.erase("recovery_pending");
        stage["budget_wait"] = e.what();
        db.Event(raw,
                 "budget-wait:" + stage.at("key").get<std::string>() + ":" +
                     std::to_string(stage.value("attempt", 0)) + ":" +
                     std::to_string(ledger.Read(raw.at("experiment_budget_id"))
                                        .at("limit_gpu_ms")
                                        .get<std::int64_t>()),
                 "action_required", "warning", e.what());
      } catch (const std::exception &e) {
        stage.erase("recovery_pending");
        stage["manual_status"] = "failed";
        stage["error_message"] = e.what();
      }
    }
    const auto latest = store.LoadModelTrainingRun(raw.at("id"));
    if (!latest || latest->payload_json != expected_payload ||
        Json::parse(latest->payload_json).value("control", std::string{}) !=
            "running")
      continue;
    auto pending_record = *latest;
    pending_record.payload_json = raw.dump();
    const auto final = BuildRunPayload(store, pending_record);
    const auto status = final.value("status", std::string{});
    if (status == "completed") {
      db.Event(raw, "completed", "completed", "info",
               "All training stages completed. Open the run to review quality "
               "goals and results.");
      raw["workflow_finished"] = true;
    }
    if (status == "failed")
      db.Event(raw,
               "failed-state:" +
                   std::to_string(raw.value("recovery_generation", 0)),
               "failed", "error",
               "Training needs recovery. Open the failed block for details.");
    if (status == "running") {
      for (const auto &s : final["stages"])
        if (s.contains("job") &&
            s["job"].value("status", std::string{}) == "running") {
          const auto job = *store.LoadModelTrainingJob(s["job"].at("id"));
          TrainingProgressStore p(job.progress_store_path);
          p.Open();
          auto state = std::find_if(
              raw["stages"].begin(), raw["stages"].end(),
              [&](const Json &item) { return item.at("key") == s.at("key"); });
          auto &work = (*state)["work_progress"];
          if (!work.is_object() ||
              work.value("job_id", std::string{}) != job.id)
            work = {{"job_id", job.id}, {"ts", Now()}};
          const auto metrics = p.Tail("metric", 1);
          if (!metrics.empty()) {
            auto value = metrics.back().payload;
            const auto ts = value.value("ts", 0.0);
            for (const auto *key :
                 {"ts", "elapsed_seconds", "gpu_budget_used_hours", "sequence",
                  "source_offset"})
              value.erase(key);
            if (!value.empty() &&
                value != work.value("metric", Json(nullptr))) {
              work["metric"] = value;
              work["ts"] = ts > 0 ? ts : Now();
            }
          }
          // A process heartbeat proves liveness, not completed work. It must
          // not hide a stuck transfer or a check that reports no records.
          const double last = work.at("ts");
          const auto minutes = raw.value("notifications", Json::object())
                                   .value("stall_minutes", 15);
          if (last > 0 && Now() - last > minutes * 60)
            db.Event(raw,
                     "stalled:" + job.id + ":" +
                         std::to_string(static_cast<long long>(last)),
                     "stalled", "warning",
                     "No measured work progress has been reported. Check the "
                     "worker, transfer speed and logs. The action has not been "
                     "stopped.");
        }
    }
    // Persist stage state and measured-progress metadata in one update.
    db.SaveRun(*latest, raw);
  }
}
} // namespace naim::controller
