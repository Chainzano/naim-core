#include "app/hostd_training_workspace_release.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include "state_apply/hostd_training_paths.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <set>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace naim::hostd {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

bool Within(const fs::path &path, const fs::path &root) {
  const auto relative = path.lexically_normal().lexically_relative(root);
  return !relative.empty() && !relative.is_absolute() &&
         *relative.begin() != "..";
}
bool Identifier(const std::string &value) {
  return !value.empty() && value.size() <= 200 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return std::isalnum(c) || c == '-' || c == '_';
         });
}
bool Digest(const std::string &value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9');
         });
}

class Journal {
public:
  Journal(const fs::path &state, const std::string &key) {
    const auto directory = state / "training-workspace-releases";
    if (fs::is_symlink(directory))
      throw std::runtime_error("Use a private workspace release directory.");
    fs::create_directories(directory);
    fs::permissions(directory, fs::perms::owner_all);
    const auto lock_path = directory / (key + ".lock");
    lock_ = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
                 0600);
    struct stat status{};
    if (lock_ < 0 || fstat(lock_, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_nlink != 1 || fchmod(lock_, 0600) != 0 ||
        flock(lock_, LOCK_EX | LOCK_NB) != 0) {
      if (lock_ >= 0)
        close(lock_);
      lock_ = -1;
      throw std::runtime_error(
          "Another release is active, or its private lock is unavailable.");
    }
    const auto path = directory / (key + ".sqlite");
    try {
      if (fs::is_symlink(path))
        throw std::runtime_error("Use a regular workspace release journal.");
      sqlite3 *raw = nullptr;
      const auto opened =
          sqlite3_open_v2(path.c_str(), &raw,
                          SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                              SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
                          nullptr);
      db_.reset(raw);
      if (opened != SQLITE_OK)
        throw std::runtime_error(
            "The workspace release journal is unavailable.");
      fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
      sqlite3_busy_timeout(raw, 5000);
      naim::sqlite_store_support::Exec(
          raw, "PRAGMA synchronous=FULL;"
               "CREATE TABLE IF NOT EXISTS release_state(id INTEGER PRIMARY "
               "KEY CHECK(id=1),document TEXT NOT NULL)");
    } catch (...) {
      close(lock_);
      lock_ = -1;
      throw;
    }
  }
  ~Journal() {
    if (lock_ >= 0)
      close(lock_);
  }
  Json Read() {
    naim::SqliteStatement query(
        db_.get(), "SELECT document FROM release_state WHERE id=1");
    return query.StepRow()
               ? Json::parse(
                     naim::sqlite_store_support::ToColumnText(query.raw(), 0))
               : Json(nullptr);
  }
  void Save(const Json &value) {
    naim::SqliteStatement query(
        db_.get(), "INSERT INTO release_state VALUES(1,?1) "
                   "ON CONFLICT(id) DO UPDATE SET document=excluded.document");
    query.BindText(1, value.dump());
    query.StepDone();
  }

private:
  int lock_ = -1;
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
};

void ReclaimRecordCopies(const TrainingPaths &paths, const Json &plan,
                         const fs::path &retained,
                         const TrainingFileReleaseIO &io, Journal &journal,
                         Json &saved) {
  if (plan.at("node_name") == plan.at("storage_node_name") ||
      (!fs::exists(retained) && !fs::is_symlink(retained)))
    return;
  if (fs::is_symlink(retained) || !fs::is_directory(retained) ||
      fs::weakly_canonical(retained) != retained)
    throw std::runtime_error("Use the exact local workspace record directory.");
  const auto relative = plan.at("records_relative_root").get<std::string>();
  const auto &publication = saved.at("receipt").at("records_publication");
  const auto manifest_sha =
      publication.at("manifest_sha256").get<std::string>();
  if (publication.at("status") != "verified" ||
      publication.at("node_name") != plan.at("storage_node_name") ||
      publication.at("manifest_relative_path") !=
          relative + "/workspace-records.json" ||
      !Digest(manifest_sha))
    throw std::runtime_error(
        "Keep records without checked canonical publication.");
  if (!saved.value("records_reclaim_ready", false)) {
    const auto manifest_path = retained / "workspace-records.json";
    paths.ValidateOutput(manifest_path);
    if (fs::is_symlink(manifest_path) || !fs::is_regular_file(manifest_path) ||
        fs::file_size(manifest_path) > 512ULL * 1024 * 1024 ||
        naim::ComputeFileSha256Hex(manifest_path.string()) != manifest_sha)
      throw std::runtime_error(
          "The retained workspace record manifest changed.");
    std::ifstream input(manifest_path);
    Json manifest;
    input >> manifest;
    if (manifest.at("release_key") != plan.at("release_key") ||
        manifest.at("job_id") != plan.at("job_id") ||
        !manifest.at("records").is_array())
      throw std::runtime_error(
          "The retained records belong to different work.");
    for (const auto &record : manifest.at("records")) {
      const fs::path member(record.at("path").get<std::string>());
      const auto sha = record.at("sha256").get<std::string>();
      const auto file = retained / member;
      if (member.empty() || member.is_absolute() ||
          member.lexically_normal() != member || *member.begin() != "files" ||
          !Digest(sha))
        throw std::runtime_error("Use a contained checked workspace record.");
      paths.ValidateOutput(file);
      if (fs::is_symlink(file) || !fs::is_regular_file(file) ||
          fs::weakly_canonical(file) != file ||
          fs::file_size(file) !=
              record.at("size_bytes").get<std::uintmax_t>() ||
          naim::ComputeFileSha256Hex(file.string()) != sha)
        throw std::runtime_error("A retained workspace record changed.");
      io.publish(file, relative + "/" + member.generic_string(), sha,
                 fs::file_size(file));
    }
    io.publish(manifest_path, relative + "/workspace-records.json",
               manifest_sha, fs::file_size(manifest_path));
    // Persist canonical confirmation before deleting any local record. A retry
    // can finish a partial removal without rewriting the original receipt.
    saved["records_reclaim_ready"] = true;
    journal.Save(saved);
  }
  fs::remove_all(retained);
}

std::vector<std::string> CheckContainers(const Json &containers,
                                         const Json &plan, const fs::path &root,
                                         const std::string &supervisor) {
  if (!containers.is_array() || containers.size() > 4096)
    throw std::runtime_error("Confirm Docker state before releasing files.");
  std::vector<std::string> removable;
  for (const auto &container : containers) {
    if (!supervisor.empty() && container.at("id") == supervisor)
      continue;
    bool mounts_root = false;
    for (const auto &mount : container.at("mounts")) {
      const fs::path path(mount.value("Source", std::string{}));
      if (!path.is_absolute())
        continue;
      const auto source = fs::weakly_canonical(path);
      mounts_root |= Within(source, root) || Within(root, source);
    }
    if (!mounts_root)
      continue;
    const auto labels = container.at("labels");
    const bool owned =
        labels.is_object() &&
        labels.value("naim.training.job", std::string{}) ==
            plan.at("job_id").get<std::string>() &&
        labels.value("naim.training.node", std::string{}) ==
            plan.at("node_name").get<std::string>() &&
        labels.value("naim.training.assignment", std::string{}) ==
            std::to_string(plan.at("source_assignment_id").get<int>()) &&
        labels.value("naim.training.output", std::string{}) == root.string();
    if (!owned || container.at("state").value("Running", true))
      throw std::runtime_error("A container still uses this workspace. Stop "
                               "its use before release.");
    const auto id = container.at("id").get<std::string>();
    if (!Digest(id))
      throw std::runtime_error(
          "Docker returned an invalid container identity.");
    removable.push_back(id);
  }
  return removable;
}
} // namespace

std::string TrainingSupervisorContainerId(std::istream &mountinfo) {
  std::string line, hostname_id, hosts_id;
  while (std::getline(mountinfo, line)) {
    std::istringstream fields(line);
    std::string mount_id, parent_id, device, source, target;
    if (!(fields >> mount_id >> parent_id >> device >> source >> target) ||
        (target != "/etc/hostname" && target != "/etc/hosts"))
      continue;
    const fs::path path(source);
    const auto id = path.parent_path().filename().string();
    if (!Digest(id) ||
        path.parent_path().parent_path().filename() != "containers" ||
        path.filename() != fs::path(target).filename())
      return {};
    auto &selected = target == "/etc/hostname" ? hostname_id : hosts_id;
    if (!selected.empty())
      return {};
    selected = id;
  }
  return !hostname_id.empty() && hostname_id == hosts_id ? hostname_id
                                                         : std::string{};
}

Json TrainingWorkspacePublicationReport(const Json &job, const Json &plan,
                                        const Json &report) {
  if (report.contains("outputs"))
    return report;
  const auto config = job.at("training_config");
  const auto manifest = config.value("executor_manifest", Json::object());
  if (!plan.at("copies").empty() ||
      (report.value("status", std::string{}) != "failed" &&
       report.value("status", std::string{}) != "stopped") ||
      report.value("gpu_count", -1) != 0 ||
      !config.value("gpu_ids", Json::array()).empty() ||
      manifest.value("id", std::string{}) != "naim-files" ||
      config.value("executor_operation", std::string{}) != "materialize" ||
      !report.value("checkpoints", Json::array()).empty() ||
      !report.value("materialized_replicas", Json::array()).empty() ||
      report.value("checkpoint_recovery", Json::object())
              .value("status", std::string{}) == "verified")
    throw std::runtime_error(
        "Keep the original outputs before workspace release.");
  auto publication = report;
  publication["outputs"] = Json::object();
  return publication;
}

Json ReleaseTrainingWorkspace(const Json &payload,
                              const TrainingFileReleaseIO &io) {
  if (!io.supervisor_container_id.empty() &&
      !Digest(io.supervisor_container_id))
    throw std::runtime_error("The worker container identity is invalid.");
  const auto plan = payload.at("plan");
  const auto context = payload.at("_training_path_context");
  const TrainingPaths paths(context);
  const auto job_id = plan.at("job_id").get<std::string>();
  const auto run_id = plan.at("run_id").get<std::string>();
  const auto key = plan.at("release_key").get<std::string>();
  auto unsigned_plan = plan;
  unsigned_plan.erase("release_key");
  if (!Identifier(job_id) || !Identifier(run_id) || !Digest(key) ||
      naim::ComputeSha256Hex(unsigned_plan.dump()) != key)
    throw std::runtime_error(
        "The workspace release plan has an invalid identity.");
  const auto storage = fs::weakly_canonical(
      fs::absolute(context.at("storage_root").get<std::string>()));
  const auto state = fs::weakly_canonical(
      fs::absolute(context.at("state_root").get<std::string>()));
  const fs::path root(plan.at("output_root").get<std::string>());
  if (root != storage / "training/workflows" / run_id / job_id ||
      fs::weakly_canonical(root) != root)
    throw std::runtime_error(
        "Release only the exact contained workflow action directory.");
  paths.ValidateOutput(root);
  Journal journal(state, key);
  auto saved = journal.Read();
  if (!saved.is_null() && saved.at("plan") != plan)
    throw std::runtime_error(
        "The workspace release journal belongs to another plan.");
  const auto relative_root =
      "training/workspace-records/" + run_id + "/" + job_id;
  if (plan.at("records_relative_root") != relative_root)
    throw std::runtime_error("Use the recorded workspace log location.");
  const auto retained = storage / relative_root;
  paths.ValidateOutput(retained);
  if (!saved.is_null() && saved.value("state", std::string{}) == "released") {
    ReclaimRecordCopies(paths, plan, retained, io, journal, saved);
    return saved.at("receipt");
  }
  if (!fs::exists(root)) {
    if (saved.is_null() ||
        (saved.value("state", std::string{}) != "records_verified" &&
         saved.value("state", std::string{}) != "deleting"))
      throw std::runtime_error(
          "The workspace is absent and has no confirmed release record.");
    ReclaimRecordCopies(paths, plan, retained, io, journal, saved);
    saved["state"] = "released";
    journal.Save(saved);
    return saved.at("receipt");
  }
  if (!saved.is_null() && saved.value("state", std::string{}) == "deleting") {
    for (const auto &id : CheckContainers(io.inspect_containers(), plan, root,
                                          io.supervisor_container_id))
      io.remove_container(id);
    fs::remove_all(root);
    ReclaimRecordCopies(paths, plan, retained, io, journal, saved);
    saved["state"] = "released";
    journal.Save(saved);
    return saved.at("receipt");
  }
  CheckContainers(io.inspect_containers(), plan, root,
                  io.supervisor_container_id);
  io.verify_outputs(); // The worker checks and confirms canonical bytes again.
  fs::create_directories(retained);
  paths.ValidateOutput(retained);
  Json records = Json::array();
  std::uintmax_t workspace_bytes = 0;
  const std::set<std::string> extensions{".json", ".jsonl", ".log", ".txt"};
  for (fs::recursive_directory_iterator entry(root), end; entry != end;
       ++entry) {
    const auto relative = entry->path().lexically_relative(root);
    const auto first = relative.begin()->string();
    bool payload_file = first == "inputs" || first == "artifact-cache";
    for (const auto &copy : plan.at("copies"))
      payload_file |= Within(entry->path(), copy.at("path").get<std::string>());
    if (entry->is_symlink()) {
      entry.disable_recursion_pending();
      continue;
    }
    if (payload_file && entry->is_directory()) {
      entry.disable_recursion_pending();
      continue;
    }
    if (!entry->is_regular_file())
      continue;
    workspace_bytes += entry->file_size();
    const auto name = entry->path().filename().string();
    if (payload_file ||
        !extensions.contains(entry->path().extension().string()) ||
        name.starts_with("training-job-") || name.ends_with(".tmp"))
      continue;
    const auto target = retained / "files" / relative;
    paths.ValidateOutput(target);
    fs::create_directories(target.parent_path());
    if (fs::is_symlink(target))
      throw std::runtime_error(
          "A retained workspace record is a symbolic link.");
    fs::copy_file(entry->path(), target, fs::copy_options::overwrite_existing);
    const auto sha = naim::ComputeFileSha256Hex(target.string());
    const auto size = fs::file_size(target);
    io.publish(target, relative_root + "/files/" + relative.generic_string(),
               sha, size);
    records.push_back({{"path", "files/" + relative.generic_string()},
                       {"sha256", sha},
                       {"size_bytes", size}});
  }
  std::sort(records.begin(), records.end(), [](const Json &a, const Json &b) {
    return a.at("path").get<std::string>() < b.at("path").get<std::string>();
  });
  const Json manifest = {{"schema_version", 1},
                         {"release_key", key},
                         {"job_id", job_id},
                         {"records", records}};
  const auto manifest_path = retained / "workspace-records.json";
  paths.ValidateOutput(manifest_path);
  if (fs::is_symlink(manifest_path))
    throw std::runtime_error(
        "The workspace record manifest is a symbolic link.");
  {
    std::ofstream file(manifest_path);
    file << manifest.dump(2) << '\n';
    file.close();
    if (!file)
      throw std::runtime_error("Cannot retain the workspace record manifest.");
  }
  const auto manifest_sha = naim::ComputeFileSha256Hex(manifest_path.string());
  io.publish(manifest_path, relative_root + "/workspace-records.json",
             manifest_sha, fs::file_size(manifest_path));
  Json receipt = {
      {"free_bytes_before", fs::space(storage).available},
      {"job_id", job_id},
      {"release_key", key},
      {"released", true},
      {"examined_bytes", workspace_bytes},
      {"records_retained", records.size()},
      {"records_publication",
       {{"status", "verified"},
        {"node_name", plan.at("storage_node_name")},
        {"manifest_relative_path", relative_root + "/workspace-records.json"},
        {"manifest_sha256", manifest_sha}}}};
  journal.Save({{"plan", plan},
                {"state", "records_verified"},
                {"receipt", receipt},
                {"records_reclaim_ready", true}});
  for (const auto &id : CheckContainers(io.inspect_containers(), plan, root,
                                        io.supervisor_container_id))
    io.remove_container(id);
  auto completed = Json{{"plan", plan},
                        {"state", "deleting"},
                        {"receipt", receipt},
                        {"records_reclaim_ready", true}};
  journal.Save(completed);
  fs::remove_all(root);
  ReclaimRecordCopies(paths, plan, retained, io, journal, completed);
  receipt["free_bytes_after"] = fs::space(storage).available;
  completed["receipt"] = receipt;
  completed["state"] = "released";
  journal.Save(completed);
  return receipt;
}
Json CleanupTrainingArtifactFiles(const Json &payload,
                                  const TrainingFileReleaseIO &io) {
  const auto plan = payload.at("plan");
  const auto context = payload.at("_training_path_context");
  const TrainingPaths paths(context);
  const auto key = plan.at("cleanup_key").get<std::string>();
  auto unsigned_plan = plan;
  unsigned_plan.erase("cleanup_key");
  if (!Digest(key) || !Digest(plan.at("cleanup_id")) ||
      naim::ComputeSha256Hex(unsigned_plan.dump()) != key ||
      !plan.at("targets").is_array() || plan.at("targets").size() > 4096)
    throw std::runtime_error("Use a bounded Controller cleanup plan.");
  const auto storage =
      fs::weakly_canonical(context.at("storage_root").get<std::string>());
  const auto state =
      fs::weakly_canonical(context.at("state_root").get<std::string>());
  Json results = Json::array();
  std::set<std::string> checked;
  for (const auto &target : plan.at("targets")) {
    const auto sha = target.at("sha256").get<std::string>();
    const auto manifest_sha = target.at("manifest_sha256").get<std::string>();
    if (!Digest(sha) || !Digest(manifest_sha) || !checked.insert(sha).second ||
        target.at("node_name") != plan.at("node_name") ||
        target.at("root_relative_path") != "training/artifacts/v2/" + sha)
      throw std::runtime_error(
          "The cleanup target has an invalid content identity.");
    const auto root = storage / "training/artifacts/v2" / sha;
    const auto manifest =
        storage / "training/artifacts/manifests" / (manifest_sha + ".json");
    if (target.at("manifest_path") != manifest.string())
      throw std::runtime_error(
          "The cleanup manifest is outside managed storage.");
    paths.ValidateOutput(root);
    paths.ValidateOutput(manifest);
    const auto guard = [&] {
      if (io.verify_outputs)
        io.verify_outputs();
      for (auto parent = root; parent != storage;
           parent = parent.parent_path()) {
        if (fs::is_symlink(parent))
          throw std::runtime_error("A cleanup path is a symbolic link.");
      }
      for (const auto &container : io.inspect_containers()) {
        if (container.at("id") == io.supervisor_container_id)
          continue;
        for (const auto &mount : container.at("mounts")) {
          const fs::path source(mount.value("Source", std::string{}));
          if (source.is_absolute() &&
              (Within(fs::weakly_canonical(source), root) ||
               Within(root, fs::weakly_canonical(source))))
            throw std::runtime_error(
                "A container still uses this artifact. Files were retained.");
        }
      }
    };
    Journal journal(state, naim::ComputeSha256Hex(key + "\n" + sha));
    auto saved = journal.Read();
    if (!saved.is_null() && saved.at("plan") != target)
      throw std::runtime_error(
          "The cleanup journal belongs to another target.");
    if (!saved.is_null() && saved.at("state") == "released") {
      results.push_back(saved.at("receipt"));
      continue;
    }
    guard();
    Json receipt;
    const bool resuming = !saved.is_null() && saved.at("state") == "deleting";
    {
      if ((!fs::is_directory(root) && !(resuming && !fs::exists(root))) ||
          fs::is_symlink(manifest) || !fs::is_regular_file(manifest) ||
          fs::file_size(manifest) > 512ULL * 1024 * 1024)
        throw std::runtime_error(
            "Keep the checked artifact and manifest before cleanup.");
      std::ifstream input(manifest, std::ios::binary);
      std::ostringstream buffer;
      buffer << input.rdbuf();
      if (!input || naim::ComputeSha256Hex(buffer.str()) != manifest_sha)
        throw std::runtime_error("The cleanup manifest changed.");
      const auto document = Json::parse(buffer.str());
      if (document.at("sha256") != sha ||
          (document.at("kind") != "model" &&
           document.at("kind") != "checkpoint") ||
          !document.at("files").is_array() || document.at("files").empty() ||
          document.at("files").size() > 1000000)
        throw std::runtime_error(
            "Only checked model and checkpoint versions can be cleaned.");
      std::set<fs::path> files;
      std::uintmax_t total = 0;
      for (const auto &entry : document.at("files")) {
        const fs::path relative(entry.at("path").get<std::string>());
        const auto file = root / "payload" / relative;
        if (relative.empty() || relative.is_absolute() ||
            relative.lexically_normal() != relative ||
            !Within(file, root / "payload") ||
            fs::weakly_canonical(file) != file || fs::is_symlink(file) ||
            !Digest(entry.at("sha256")) || !files.insert(file).second)
          throw std::runtime_error(
              "A cleanup file is outside its checked manifest.");
        const auto expected_size = entry.at("size_bytes").get<std::uintmax_t>();
        total += expected_size;
        if (resuming && !fs::exists(file))
          continue;
        if (!fs::is_regular_file(file) || fs::file_size(file) != expected_size)
          throw std::runtime_error(
              "An artifact file changed. Files were retained.");
        if (naim::ComputeFileSha256Hex(file.string(), [&](std::uintmax_t) {
              if (io.verify_outputs)
                io.verify_outputs();
            }) != entry.at("sha256").get<std::string>())
          throw std::runtime_error(
              "An artifact file changed. Files were retained.");
      }
      if (fs::exists(root))
        for (const auto &entry : fs::recursive_directory_iterator(root)) {
          if (entry.is_symlink() ||
              (!entry.is_directory() &&
               (!entry.is_regular_file() || !files.contains(entry.path()))))
            throw std::runtime_error(
                "The artifact contains an unlisted file. Files were retained.");
        }
      if (total != target.at("size_bytes").get<std::uintmax_t>())
        throw std::runtime_error(
            "The artifact size differs from the cleanup preview.");
      receipt = {{"sha256", sha},
                 {"manifest_sha256", manifest_sha},
                 {"logical_bytes", total},
                 {"free_bytes_before", fs::space(storage).available},
                 {"root_relative_path", target.at("root_relative_path")}};
      if (resuming)
        receipt = saved.at("receipt");
      else
        journal.Save(
            {{"plan", target}, {"state", "deleting"}, {"receipt", receipt}});
    }
    guard();
    fs::remove_all(root);
    receipt["free_bytes_after"] = fs::space(storage).available;
    receipt["state"] = "released";
    journal.Save(
        {{"plan", target}, {"state", "released"}, {"receipt", receipt}});
    results.push_back(receipt);
  }
  return {{"cleanup_id", plan.at("cleanup_id")},
          {"cleanup_key", key},
          {"complete", true},
          {"targets", results}};
}
} // namespace naim::hostd
