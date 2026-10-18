#include "training/training_artifacts.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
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
        "observations"})
    value.erase(key);
  auto &references = value.at("dependencies");
  std::sort(references.begin(), references.end(),
            [](const auto &a, const auto &b) {
              return a.at("key").template get<std::string>() <
                     b.at("key").template get<std::string>();
            });
  return value;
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
  Exec(raw, "CREATE TABLE IF NOT EXISTS training_artifact_versions("
            "sha256 TEXT PRIMARY KEY,name TEXT NOT NULL,metadata_json TEXT NOT "
            "NULL,created_at_ms INTEGER NOT NULL);"
            "CREATE TABLE IF NOT EXISTS training_artifact_replicas("
            "id TEXT PRIMARY KEY,sha256 TEXT NOT NULL,node_name TEXT NOT NULL,"
            "replica_json TEXT NOT NULL,verified_at_ms INTEGER NOT NULL,state "
            "TEXT NOT NULL);"
            "CREATE INDEX IF NOT EXISTS training_artifact_replicas_version ON "
            "training_artifact_replicas(sha256,node_name,state);");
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
      (failed ? report.value("status", std::string{}) != "failed"
              : (report.value("status", std::string{}) != "completed" &&
                 report.value("status", std::string{}) != "stopped")))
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
    const auto aggregate = report.at("storage_publication");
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
          const auto replica = location.dump();
          const auto replica_id =
              naim::ComputeSha256Hex(item->first + "\n" + replica);
          Statement copy(db_.get(),
                         "INSERT OR IGNORE INTO training_artifact_replicas "
                         "VALUES(?1,?2,?3,?4,?5,'ready')");
          copy.BindText(1, replica_id);
          copy.BindText(2, item->first);
          copy.BindText(3, job->node_name);
          copy.BindText(4, replica);
          copy.BindInt64(5, now);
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
    for (const auto &sha : roots)
      Resolve(sha, job->node_name, false);
    Exec(db_.get(), "COMMIT");
  } catch (...) {
    sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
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
    Statement copies(db_.get(), "SELECT replica_json,verified_at_ms,state FROM "
                                "training_artifact_replicas WHERE sha256=?1 "
                                "ORDER BY verified_at_ms DESC,id");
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
    items.push_back(std::move(value));
  }
  return items;
}
} // namespace naim::controller
