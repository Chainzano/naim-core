#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include "naim/state/state_json.h"
#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
bool Digest(const std::string &s) {
  return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}
std::string Sha(std::string value) {
  if (value.starts_with("artifact-"))
    value.erase(0, 9);
  if (!Digest(value))
    throw std::invalid_argument("Select a checked artifact version to retain.");
  return value;
}
void Collect(const Json &value, std::set<std::string> &hashes,
             std::size_t depth = 0) {
  if (depth > 256)
    throw std::invalid_argument("Artifact references are nested too deeply.");
  if (value.is_string()) {
    const auto text = value.get<std::string>();
    if (Digest(text))
      hashes.insert(text);
    else if (text.starts_with("artifact-") && Digest(text.substr(9)))
      hashes.insert(text.substr(9));
  } else if (value.is_structured())
    for (const auto &item : value)
      Collect(item, hashes, depth + 1);
}
bool ReferencesPath(const Json &value, const std::filesystem::path &root) {
  if (value.is_string()) {
    const std::filesystem::path path(value.get<std::string>());
    if (!path.is_absolute())
      return false;
    const auto relative =
        path.lexically_normal().lexically_relative(root.lexically_normal());
    return !relative.empty() && !relative.is_absolute() &&
           *relative.begin() != "..";
  }
  if (value.is_structured())
    for (const auto &item : value)
      if (ReferencesPath(item, root))
        return true;
  return false;
}
bool Live(const std::string &status) {
  return status == "queued" || status == "running" || status == "stopping";
}
} // namespace
TrainingArtifactCleanup::TrainingArtifactCleanup(ControllerStore &store)
    : store_(store) {
  TrainingArtifacts artifacts(store);
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(store.db_path().c_str(), &raw, SQLITE_OPEN_READWRITE,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Artifact cleanup storage is unavailable.");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 10000);
  Exec(raw,
       "CREATE TABLE IF NOT EXISTS training_artifact_outputs(job_id TEXT NOT "
       "NULL,sha256 TEXT NOT NULL,PRIMARY KEY(job_id,sha256));"
       "CREATE TABLE IF NOT EXISTS training_artifact_cleanups(id TEXT PRIMARY "
       "KEY,run_id TEXT NOT NULL,plan_json TEXT NOT NULL,state TEXT NOT "
       "NULL,assignments_json TEXT NOT NULL DEFAULT '[]',result_json TEXT);");
}
void TrainingArtifactCleanup::Authorize(const Json &run, int actor,
                                        const std::string &key_id, bool purge) {
  const auto user = store_.LoadUserById(actor);
  if (purge) {
    if (!user || user->role != "admin")
      throw std::invalid_argument(
          "General model deletion requires an administrator.");
    if (!key_id.empty()) {
      const auto key = McpKeys(store_.db_path()).Read(key_id);
      if (key.at("owner_user_id") != actor ||
          !McpKeys::Allows(key, "models", true) ||
          key.at("model_delete") != "all")
        throw std::invalid_argument(
            "This key does not permit general model deletion.");
    }
    return;
  }
  if (!user || (user->role != "admin" && user->role != "training_operator"))
    throw std::invalid_argument("Training cleanup needs a training operator.");
  if (user->role != "admin" &&
      run.value("operator", Json::object()).value("user_id", 0) != actor)
    throw std::invalid_argument("Clean only training runs that you own.");
  if (!key_id.empty()) {
    const auto key = McpKeys(store_.db_path()).Read(key_id);
    if (key.at("owner_user_id") != actor ||
        !McpKeys::Allows(key, "training", true) ||
        key.at("model_delete") == "none")
      throw std::invalid_argument(
          "This MCP key does not permit training cleanup.");
    if (key.at("model_delete") == "all" && user->role != "admin")
      throw std::invalid_argument("General cleanup requires an administrator.");
    if (key.at("model_delete") != "all" &&
        run.value("mcp_key_id", std::string{}) != key_id)
      throw std::invalid_argument("Clean only runs created by this MCP key.");
  }
}
Json TrainingArtifactCleanup::Plan(const Json &run,
                                   const std::string &keep_value, int actor,
                                   const std::string &key, bool persist,
                                   const std::string &retirement_id,
                                   const std::string &purge_value) {
  const bool purge = !purge_value.empty();
  Authorize(run, actor, key, purge);
  const auto keep = purge ? std::string{} : Sha(keep_value);
  const auto purge_sha = purge ? Sha(purge_value) : std::string{};
  TrainingArtifacts artifacts(store_);
  const auto versions = artifacts.List();
  std::map<std::string, Json> metadata;
  for (const auto &version : versions)
    metadata.emplace(Sha(version.at("id")), version);
  const auto selected = purge ? purge_sha : keep;
  if (!metadata.contains(selected) ||
      metadata.at(selected).at("kind") != "model")
    throw std::invalid_argument(
        "Retain a checked model before cleaning candidates.");
  if (!purge && !metadata.at(keep).value("available", false))
    throw std::invalid_argument(
        "The retained model needs a checked available copy.");
  std::set<std::string> candidates, protected_hashes;
  if (!purge)
    protected_hashes.insert(keep);
  Json retained = Json::array();
  Json retained_attempts = Json::array();
  for (const auto &stage : run.at("stages")) {
    if (stage.value("reused", false))
      continue;
    for (const auto &job_id : stage.at("job_ids")) {
      const auto job = store_.LoadModelTrainingJob(job_id);
      if (!job || Live(job->status))
        continue;
      const auto config = Json::parse(job->training_config_json);
      const auto gpus = config.value("gpu_ids", Json::array());
      if (!gpus.is_array() || gpus.empty() ||
          job->runner_profile != "naim-executor")
        continue;
      Statement known(
          db_.get(),
          "SELECT 1 FROM training_artifact_outputs WHERE job_id=?1 LIMIT 1");
      known.BindText(1, job->id);
      if (!known.StepRow()) {
        // Failed attempts without checked checkpoints have no output versions
        // to collect. Keep their workspace and continue with verified outputs.
        if (job->status == "failed" && !artifacts.CanRetireWorkspace(job->id)) {
          retained_attempts.push_back(
              {{"job_id", job->id},
               {"reason_code", "unverified_attempt"},
               {"reason", "Keep failed work without checked checkpoint "
                          "publication."}});
          continue;
        }
        artifacts.RegisterJob(job->id, job->output_name);
      }
      Statement outputs(
          db_.get(),
          "SELECT sha256 FROM training_artifact_outputs WHERE job_id=?1");
      outputs.BindText(1, job->id);
      while (outputs.StepRow()) {
        const auto hash = ToColumnText(outputs.raw(), 0);
        candidates.insert(hash);
      }
    }
  }
  for (const auto &version : artifacts.List())
    metadata[Sha(version.at("id"))] = version;
  std::erase_if(candidates, [&](const std::string &hash) {
    return !metadata.contains(hash) ||
           (metadata.at(hash).at("kind") != "model" &&
            metadata.at(hash).at("kind") != "checkpoint");
  });
  if (purge) {
    bool saved = false;
    for (const auto &stage : run.at("stages")) {
      const auto result = stage.value("result", Json::object());
      saved |= result.contains("library_run_id") &&
               result.value("sha256", std::string{}) == purge_sha;
    }
    if (!saved)
      throw std::invalid_argument(
          "The selected model is not a saved result of this run.");
    candidates = {purge_sha};
  }
  // A caller can retain additional models, but cannot unpin the recorded
  // winner.
  for (const auto &node :
       run.value("graph", Json::object()).value("nodes", Json::array())) {
    const auto type = node.value("type", std::string{});
    if (type != "register_model" && type != "save_model" &&
        type != "select_result" && type != "select_best" && type != "publish" &&
        type != "select_model")
      continue;
    for (const auto &stage : run.at("stages"))
      if (stage.at("key") == node.at("id"))
        Collect(stage.value("result", Json::object()), protected_hashes);
  }

  if (purge)
    protected_hashes.erase(purge_sha);

  for (const auto &record : store_.LoadModelTrainingRuns()) {
    if (record.id == run.at("id").get<std::string>())
      continue;
    Collect(Json::parse(record.payload_json), protected_hashes);
  }
  for (const auto &job : store_.LoadModelTrainingJobs())
    if (Live(job.status))
      Collect(Json::parse(job.training_config_json), protected_hashes);
  // Artifacts outside this cleanup retain their functional dependency trees.
  for (const auto &[hash, version] : metadata)
    if (!candidates.contains(hash) && version.at("kind") != "report")
      protected_hashes.insert(hash);
  std::function<void(const std::string &, int)> protect =
      [&](const std::string &hash, int depth) {
        if (depth > 32)
          throw std::invalid_argument(
              "The artifact dependency tree is too deep.");
        if (!metadata.contains(hash))
          return;
        for (const auto &dependency :
             metadata.at(hash).value("dependencies", Json::array())) {
          const auto child = Sha(dependency.at("sha256"));
          if (protected_hashes.insert(child).second)
            protect(child, depth + 1);
        }
      };
  const auto roots = protected_hashes;
  for (const auto &hash : roots)
    protect(hash, 0);
  std::vector<Json> plane_states;
  for (const auto &plane : store_.LoadDesiredStates())
    plane_states.push_back(Json::parse(naim::SerializeDesiredStateJson(plane)));
  Json targets = Json::array();
  std::set<std::string> selected_copies;
  for (const auto &hash : candidates) {
    const auto &version = metadata.at(hash);
    bool referenced = protected_hashes.contains(hash);
    for (const auto &copy : version.at("replicas"))
      for (const auto &plane : plane_states)
        referenced |= ReferencesPath(plane, copy.at("path").get<std::string>());
    if (referenced) {
      retained.push_back(
          {{"sha256", hash},
           {"reason_code", "protected"},
           {"reason", "Selected, shared or used by other work."}});
      continue;
    }
    bool eligible = true;
    for (const auto &copy : version.at("replicas")) {
      if (copy.at("state") != "ready" &&
          (retirement_id.empty() ||
           copy.at("state") != "cleanup-" + retirement_id))
        continue;
      const auto host = store_.LoadRegisteredHost(copy.at("node_name"));
      if (!host) {
        eligible = false;
        break;
      }
      const auto caps = Json::parse(host->capabilities_json);
      const auto storage = caps.value(
          "storage_root", caps.value("capacity_summary", Json::object())
                              .value("storage_root", std::string{}));
      const auto canonical =
          std::filesystem::path(storage) / "training/artifacts/v2" / hash;
      const auto relative =
          std::filesystem::path(copy.at("path").get<std::string>())
              .lexically_normal()
              .lexically_relative(canonical);
      if (!std::filesystem::path(storage).is_absolute() || storage == "/" ||
          relative.empty() || relative.is_absolute() ||
          *relative.begin() == ".." ||
          caps.value("runtime_capabilities", Json::object())
                  .value("training_artifact_cleanup", 0) != 1) {
        eligible = false;
        break;
      }
    }
    if (!eligible) {
      retained.push_back(
          {{"sha256", hash},
           {"reason_code", "unmanaged_copy"},
           {"reason", "Release completed workspace copies first and use "
                      "storage nodes with checked cleanup support."}});
      continue;
    }
    bool supported = false;
    for (const auto &copy : version.at("replicas")) {
      if (copy.at("state") != "ready" &&
          (retirement_id.empty() ||
           copy.at("state") != "cleanup-" + retirement_id))
        continue;
      const auto host = store_.LoadRegisteredHost(copy.at("node_name"));
      if (!host)
        continue;
      const auto capabilities = Json::parse(host->capabilities_json);
      if (capabilities.value("runtime_capabilities", Json::object())
              .value("training_artifact_cleanup", 0) != 1)
        continue;
      const auto root = capabilities.value(
          "storage_root", capabilities.value("capacity_summary", Json::object())
                              .value("storage_root", std::string{}));
      const auto path =
          std::filesystem::path(copy.at("path").get<std::string>())
              .lexically_normal();
      const auto canonical =
          std::filesystem::path(root) / "training/artifacts/v2" / hash;
      const auto relative = path.lexically_relative(canonical);
      // Canonical copies have a content-addressed deletion boundary. Working
      // copies are handled by the separate checked workspace-release block.
      if (relative.empty() || relative.is_absolute() ||
          *relative.begin() == "..")
        continue;
      if (!selected_copies.insert(host->node_name + "\n" + hash).second)
        continue;
      targets.push_back(
          {{"sha256", hash},
           {"node_name", host->node_name},
           {"root_relative_path", "training/artifacts/v2/" + hash},
           {"root_path", canonical.string()},
           {"manifest_path", copy.at("manifest_path")},
           {"manifest_sha256", copy.at("manifest_sha256")},
           {"size_bytes", version.at("size_bytes")}});
      supported = true;
    }
    if (!supported)
      retained.push_back(
          {{"sha256", hash},
           {"reason",
            "No checked canonical copy on a worker with cleanup support."}});
  }
  Json plan{{"run_id", run.at("id")},
            {"keep_sha256", keep},
            {"actor_user_id", actor},
            {"key_id", key},
            {"targets", targets},
            {"retained", retained},
            {"retained_attempts", retained_attempts}};
  plan["purge_sha256"] = purge_sha;
  plan["references_sha256"] = naim::ComputeSha256Hex(plan.dump());
  const auto id = naim::ComputeSha256Hex(naim::RandomTokenBase64());
  plan["id"] = id;
  if (!persist)
    return {{"plan", plan}, {"complete", true}, {"preview", true}};
  Statement save(db_.get(), "INSERT OR IGNORE INTO "
                            "training_artifact_cleanups(id,run_id,plan_json,"
                            "state) VALUES(?1,?2,?3,'preview')");
  save.BindText(1, id);
  save.BindText(2, run.at("id"));
  save.BindText(3, plan.dump());
  save.StepDone();
  return {{"plan", plan}, {"complete", true}, {"preview", true}};
}
Json TrainingArtifactCleanup::Enqueue(const std::string &id, int actor,
                                      const std::string &key) {
  Statement read(db_.get(), "SELECT run_id,plan_json,state FROM "
                            "training_artifact_cleanups WHERE id=?1");
  read.BindText(1, id);
  if (!read.StepRow())
    throw std::out_of_range("Cleanup plan not found.");
  const auto plan = Json::parse(ToColumnText(read.raw(), 1));
  if (plan.at("actor_user_id") != actor || plan.at("key_id") != key)
    throw std::invalid_argument(
        "Use the key and owner that created the cleanup plan.");
  const auto run_id = ToColumnText(read.raw(), 0);
  const auto previous_state = ToColumnText(read.raw(), 2);
  sqlite3_reset(read.raw());
  const auto run = store_.LoadModelTrainingRun(run_id);
  if (!run)
    throw std::out_of_range("Cleanup source run not found.");
  Authorize(Json::parse(run->payload_json), actor, key,
            !plan.value("purge_sha256", std::string{}).empty());
  if (previous_state == "completed" || previous_state == "queued")
    return Inspect(id);
  // Rebuild before issuing deletion. A new reference must invalidate the
  // preview.
  const auto fresh =
      Plan(Json::parse(run->payload_json), plan.at("keep_sha256"), actor, key,
           false, id, plan.value("purge_sha256", std::string{}))
          .at("plan");
  if (previous_state == "preview" &&
      fresh.at("references_sha256") != plan.at("references_sha256"))
    throw std::invalid_argument(
        "Cleanup references changed. Inspect a new preview.");
  if (previous_state != "preview") {
    for (const auto &target : plan.at("targets"))
      for (const auto &retained : fresh.at("retained"))
        if (retained.at("sha256") == target.at("sha256") &&
            retained.value("reason_code", std::string{}) == "protected")
          throw std::invalid_argument("Another consumer now uses this cleanup "
                                      "target. Files were retained.");
  }
  if (previous_state == "failed" || previous_state == "stopped") {
    Statement previous(
        db_.get(),
        "SELECT assignments_json FROM training_artifact_cleanups WHERE id=?1");
    previous.BindText(1, id);
    previous.StepRow();
    const auto previous_assignments =
        Json::parse(ToColumnText(previous.raw(), 0));
    sqlite3_reset(previous.raw());
    for (const auto &value : previous_assignments) {
      const auto assignment = store_.LoadHostAssignment(value.get<int>());
      if (assignment && assignment->status == HostAssignmentStatus::Failed)
        store_.RetryFailedHostAssignment(
            assignment->id, "Retry the same checked artifact cleanup plan");
    }
    Statement queued(
        db_.get(),
        "UPDATE training_artifact_cleanups SET state='queued' WHERE id=?1");
    queued.BindText(1, id);
    queued.StepDone();
    return Inspect(id);
  }
  Json assignments = Json::array();
  std::map<std::string, Json> nodes;
  for (const auto &target : plan.at("targets")) {
    const std::string node = target.at("node_name");
    if (!nodes.contains(node))
      nodes[node] = Json::array();
    nodes[node].push_back(target);
  }
  if (previous_state == "preview") {
    Exec(db_.get(), "BEGIN IMMEDIATE");
    try {
      std::set<std::string> marked;
      for (const auto &target : plan.at("targets")) {
        const auto hash = target.at("sha256").get<std::string>();
        if (marked.insert(hash).second) {
          Statement tombstone(db_.get(),
                              "INSERT OR IGNORE INTO "
                              "training_artifact_tombstones(sha256,cleanup_id,"
                              "state) VALUES(?1,?2,'pending')");
          tombstone.BindText(1, hash);
          tombstone.BindText(2, id);
          tombstone.StepDone();
          if (sqlite3_changes(db_.get()) != 1)
            throw std::invalid_argument(
                "This artifact already has a deletion record. Reconcile it "
                "before another cleanup.");
        }
        Statement retire(
            db_.get(), "UPDATE training_artifact_replicas SET state=?3 WHERE "
                       "sha256=?1 AND node_name=?2 AND state='ready' AND "
                       "(json_extract(replica_json,'$.path')=?4 OR "
                       "substr(json_extract(replica_json,'$.path'),1,length(?4)"
                       "+1)=?4||'/')");
        retire.BindText(1, target.at("sha256"));
        retire.BindText(2, target.at("node_name"));
        retire.BindText(3, "cleanup-" + id);
        retire.BindText(4,
                        target.at("root_path").get<std::string>() + "/payload");
        retire.StepDone();
        if (sqlite3_changes(db_.get()) < 1)
          throw std::invalid_argument(
              "Cleanup copies changed. Inspect a new preview.");
      }
      Statement update(db_.get(),
                       "UPDATE training_artifact_cleanups SET state='issuing' "
                       "WHERE id=?1 AND state='preview'");
      update.BindText(1, id);
      update.StepDone();
      if (sqlite3_changes(db_.get()) != 1)
        throw std::invalid_argument("Cleanup is already being issued.");
      Exec(db_.get(), "COMMIT");
    } catch (...) {
      sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
      throw;
    }
  }
  for (const auto &[node, targets] : nodes) {
    HostAssignment assignment;
    assignment.node_name = node;
    assignment.plane_name = "training-cleanup:" + id;
    assignment.assignment_type = "model-training-artifact-cleanup";
    assignment.desired_generation = 1;
    Json work{{"cleanup_id", id}, {"node_name", node}, {"targets", targets}};
    work["cleanup_key"] = naim::ComputeSha256Hex(work.dump());
    assignment.desired_state_json = Json{{"plan", work}}.dump();
    assignments.push_back(store_.EnsureHostAssignment(assignment));
  }
  int cutoff = 0;
  for (const auto &value : assignments)
    cutoff = std::max(cutoff, value.get<int>());
  Statement epoch(
      db_.get(),
      "UPDATE training_artifact_tombstones SET "
      "cutoff_assignment_id=MAX(cutoff_assignment_id,?2) WHERE cleanup_id=?1");
  epoch.BindText(1, id);
  epoch.BindInt(2, cutoff);
  epoch.StepDone();
  Statement save(db_.get(), "UPDATE training_artifact_cleanups SET "
                            "state='queued',assignments_json=?2 WHERE id=?1");
  save.BindText(1, id);
  save.BindText(2, assignments.dump());
  save.StepDone();
  return Inspect(id);
}
Json TrainingArtifactCleanup::ReadOwned(const std::string &id,
                                        const std::string &run, int actor,
                                        const std::string &key) {
  // Inspect updates the state of the plan from the work of the nodes.
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  Statement q(db_.get(), "SELECT plan_json FROM training_artifact_cleanups "
                         "WHERE id=?1 AND run_id=?2");
  q.BindText(1, id);
  q.BindText(2, run);
  const auto plan =
      q.StepRow() ? Json::parse(ToColumnText(q.raw(), 0)) : Json::object();
  sqlite3_reset(q.raw());
  // The same answer for an unknown plan and for a plan of another owner.
  if (plan.empty() || plan.at("actor_user_id") != actor ||
      (!key.empty() && plan.at("key_id") != key))
    throw std::out_of_range("Cleanup plan not found.");
  return Inspect(id);
}
Json TrainingArtifactCleanup::Cancel(const std::string &id) {
  Statement q(
      db_.get(),
      "SELECT assignments_json FROM training_artifact_cleanups WHERE id=?1");
  q.BindText(1, id);
  if (!q.StepRow())
    throw std::out_of_range("Cleanup plan not found.");
  const auto assignments = Json::parse(ToColumnText(q.raw(), 0));
  sqlite3_reset(q.raw());
  for (const auto &value : assignments) {
    const auto assignment = store_.LoadHostAssignment(value.get<int>());
    if (assignment && assignment->status != HostAssignmentStatus::Applied &&
        assignment->status != HostAssignmentStatus::Failed)
      store_.UpdateHostAssignmentStatus(
          assignment->id, HostAssignmentStatus::Failed,
          "Artifact cleanup stopped. Retain the plan to reconcile or retry.");
  }
  Statement save(db_.get(),
                 "UPDATE training_artifact_cleanups SET state='stopped' WHERE "
                 "id=?1 AND state!='completed'");
  save.BindText(1, id);
  save.StepDone();
  return {{"plan_id", id}, {"state", "stopped"}, {"complete", false}};
}
void TrainingArtifactCleanup::ReconcileKeyAccess() {
  Statement q(db_.get(),
              "SELECT id,run_id,plan_json FROM training_artifact_cleanups "
              "WHERE state IN ('issuing','queued')");
  std::vector<std::string> cancelled;
  while (q.StepRow()) {
    const auto plan = Json::parse(ToColumnText(q.raw(), 2));
    const auto key = plan.value("key_id", std::string{});
    if (key.empty())
      continue;
    try {
      const auto run = store_.LoadModelTrainingRun(ToColumnText(q.raw(), 1));
      if (!run)
        throw std::invalid_argument("Cleanup source was removed.");
      Authorize(Json::parse(run->payload_json), plan.at("actor_user_id"), key,
                !plan.value("purge_sha256", std::string{}).empty());
    } catch (const std::exception &) {
      cancelled.push_back(ToColumnText(q.raw(), 0));
    }
  }
  for (const auto &id : cancelled)
    Cancel(id);
}
Json TrainingArtifactCleanup::Inspect(const std::string &id) {
  Statement q(db_.get(), "SELECT plan_json,state,assignments_json FROM "
                         "training_artifact_cleanups WHERE id=?1");
  q.BindText(1, id);
  if (!q.StepRow())
    throw std::out_of_range("Cleanup plan not found.");
  const auto plan = Json::parse(ToColumnText(q.raw(), 0));
  auto state = ToColumnText(q.raw(), 1);
  const auto assignments = Json::parse(ToColumnText(q.raw(), 2));
  sqlite3_reset(q.raw());
  const bool finalized = state == "completed";
  Json receipts = Json::array();
  bool complete = state == "queued" || state == "completed", failed = false;
  for (const auto &value : assignments) {
    const auto assignment = store_.LoadHostAssignment(value.get<int>());
    if (!assignment) {
      complete = false;
      continue;
    }
    if (assignment->status == HostAssignmentStatus::Failed) {
      failed = true;
      complete = false;
      continue;
    }
    if (assignment->status != HostAssignmentStatus::Applied) {
      complete = false;
      continue;
    }
    const auto receipt =
        Json::parse(assignment->progress_json).at("artifact_cleanup");
    const auto work = Json::parse(assignment->desired_state_json).at("plan");
    if (receipt.at("cleanup_key") != work.at("cleanup_key") ||
        receipt.at("cleanup_id") != id)
      throw std::invalid_argument(
          "The cleanup receipt belongs to another plan.");
    if (!receipt.value("complete", false) ||
        !receipt.at("targets").is_array() ||
        receipt.at("targets").size() != work.at("targets").size())
      throw std::invalid_argument(
          "The cleanup receipt has incomplete file results.");
    std::set<std::string> received;
    for (const auto &target : work.at("targets")) {
      const auto found = std::find_if(
          receipt.at("targets").begin(), receipt.at("targets").end(),
          [&](const Json &item) {
            return item.at("sha256") == target.at("sha256") &&
                   item.at("manifest_sha256") == target.at("manifest_sha256") &&
                   item.at("root_relative_path") ==
                       target.at("root_relative_path") &&
                   item.at("state") == "released" &&
                   item.at("logical_bytes") == target.at("size_bytes");
          });
      if (found == receipt.at("targets").end() ||
          !received.insert(target.at("sha256").get<std::string>()).second)
        throw std::invalid_argument(
            "A cleanup target has no matching checked receipt.");
    }
    receipts.push_back(receipt);
    for (const auto &target : work.at("targets")) {
      if (finalized)
        break;
      Statement released(
          db_.get(),
          "UPDATE training_artifact_replicas SET state='released' WHERE "
          "sha256=?1 AND node_name=?2 AND state=?3");
      released.BindText(1, target.at("sha256"));
      released.BindText(2, assignment->node_name);
      released.BindText(3, "cleanup-" + id);
      released.StepDone();
    }
  }
  if ((complete || failed) && !finalized) {
    state = complete ? "completed" : state == "stopped" ? "stopped" : "failed";
    if (complete) {
      Statement tombstones(
          db_.get(), "UPDATE training_artifact_tombstones SET state='released' "
                     "WHERE cleanup_id=?1 AND state='pending'");
      tombstones.BindText(1, id);
      tombstones.StepDone();
    }
    Statement save(db_.get(), "UPDATE training_artifact_cleanups SET "
                              "state=?2,result_json=?3 WHERE id=?1");
    save.BindText(1, id);
    save.BindText(2, state);
    save.BindText(3, receipts.dump());
    save.StepDone();
  }
  return {{"plan_id", id},
          {"state", state},
          {"complete", complete},
          {"receipts", receipts},
          {"retained", plan.at("retained")},
          {"retained_attempts", plan.value("retained_attempts", Json::array())},
          {"targets", plan.at("targets")}};
}
} // namespace naim::controller
