#include "naim/state/skills_factory_repository.h"

#include <fcntl.h>
#include <rocksdb/db.h>
#include <rocksdb/table.h>
#include <rocksdb/write_batch.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <boost/interprocess/sync/file_lock.hpp>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <set>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {
namespace {

using Statement = SqliteStatement;
using nlohmann::json;
using sqlite_store_support::Exec;

constexpr const char* kRecordPrefix = "skill:";
constexpr const char* kVersionKey = "meta:version";
constexpr const char* kPendingKey = "meta:pending";
constexpr const char* kSqlCleanupKey = "meta:sqlite_cleanup";
constexpr const char* kLegacySelect =
    "SELECT id, name, group_path, description, content, match_terms_json, "
    "internal, "
    "created_at, updated_at, match_patterns_json, tool_groups_json, "
    "allowed_tools_json, "
    "output_contract, skill_execution_mode, routing_contract_json FROM "
    "skills_factory_skills";

// POSIX file locks are process-wide. Also serialize threads and separate
// connections in this process; one mutex avoids an unbounded registry of paths.
std::timed_mutex repository_mutex;

// Every controller store of a path runs Initialize, and each HTTP request
// and worker tick opens a store. Opening RocksDB there each time recovered
// its log and wrote a new manifest about 44 times a second on main. The
// canonical store is opened once per path in a process; each store
// operation still opens it and recovers the SQL index.
std::mutex initialized_mutex;
std::set<std::string>& InitializedStores() {
  static std::set<std::string> paths;
  return paths;
}
void RememberInitialized(const std::filesystem::path& path) {
  std::lock_guard guard(initialized_mutex);
  InitializedStores().insert(path.string());
}

class StoreLock final {
 public:
  explicit StoreLock(const std::filesystem::path& path)
      : thread_lock_(repository_mutex, std::defer_lock) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (!thread_lock_.try_lock_until(deadline)) {
      throw std::runtime_error("timed out waiting for canonical skills thread lock");
    }
    const auto lock_path = path.string() + ".lock";
    // Never truncate or unlink this file: all processes must lock the same
    // inode.
    const int descriptor = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (descriptor < 0) {
      throw std::runtime_error("cannot create canonical skills lock: " + lock_path);
    }
    const int permission_status = ::fchmod(descriptor, 0600);
    ::close(descriptor);
    if (permission_status != 0) {
      throw std::runtime_error("cannot protect canonical skills lock: " + lock_path);
    }
    lock_ = std::make_unique<boost::interprocess::file_lock>(lock_path.c_str());
    while (!lock_->try_lock()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        throw std::runtime_error("timed out waiting for canonical skills file lock");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    locked_ = true;
  }

  ~StoreLock() {
    if (locked_) {
      lock_->unlock();
    }
  }

 private:
  std::unique_lock<std::timed_mutex> thread_lock_;
  std::unique_ptr<boost::interprocess::file_lock> lock_;
  bool locked_ = false;
};

void Check(const rocksdb::Status& status) {
  if (!status.ok()) {
    throw std::runtime_error("canonical skills RocksDB: " + status.ToString());
  }
}

rocksdb::WriteOptions DurableWrite() {
  rocksdb::WriteOptions options;
  options.sync = true;
  return options;
}

std::unique_ptr<rocksdb::DB> OpenStore(const std::filesystem::path& path, bool create) {
  if (create && ::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
    throw std::runtime_error("cannot create canonical skills directory: " + path.string());
  }
  struct stat info{};
  if (::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
      ::chmod(path.c_str(), 0700) != 0) {
    throw std::runtime_error("cannot access private canonical skills directory: " + path.string());
  }
  rocksdb::Options options;
  options.create_if_missing = create;
  options.paranoid_checks = true;
  options.max_open_files = 32;
  options.max_background_jobs = 1;
  options.write_buffer_size = 1024U * 1024U;
  options.max_write_buffer_number = 2;
  options.max_total_wal_size = 4U * 1024U * 1024U;
  options.keep_log_file_num = 2;
  options.max_log_file_size = 1024U * 1024U;
  rocksdb::BlockBasedTableOptions table;
  table.no_block_cache = true;
  options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table));
  std::unique_ptr<rocksdb::DB> db;
  Check(rocksdb::DB::Open(options, path.string(), &db));
  return db;
}

std::optional<std::string> Get(rocksdb::DB& db, const std::string& key) {
  std::string value;
  const auto status = db.Get(rocksdb::ReadOptions{}, key, &value);
  if (status.IsNotFound()) {
    return std::nullopt;
  }
  Check(status);
  return value;
}

std::string Encode(const SkillsFactorySkillRecord& skill) {
  return json{{"version", 1},
              {"id", skill.id},
              {"name", skill.name},
              {"group_path", skill.group_path},
              {"description", skill.description},
              {"content", skill.content},
              {"match_terms", skill.match_terms},
              {"internal", skill.internal},
              {"created_at", skill.created_at},
              {"updated_at", skill.updated_at},
              {"match_patterns", skill.match_patterns},
              {"tool_groups", skill.tool_groups},
              {"allowed_tools", skill.allowed_tools},
              {"output_contract", skill.output_contract},
              {"execution_mode", skill.execution_mode},
              {"routing_contract_json", skill.routing_contract_json}}
      .dump();
}

SkillsFactorySkillRecord Decode(const std::string& value) {
  const auto data = json::parse(value);
  if (data.at("version").get<int>() != 1) {
    throw std::runtime_error("unsupported canonical skills record version");
  }
  SkillsFactorySkillRecord skill;
  data.at("id").get_to(skill.id);
  data.at("name").get_to(skill.name);
  data.at("group_path").get_to(skill.group_path);
  data.at("description").get_to(skill.description);
  data.at("content").get_to(skill.content);
  data.at("match_terms").get_to(skill.match_terms);
  data.at("internal").get_to(skill.internal);
  data.at("created_at").get_to(skill.created_at);
  data.at("updated_at").get_to(skill.updated_at);
  data.at("match_patterns").get_to(skill.match_patterns);
  data.at("tool_groups").get_to(skill.tool_groups);
  data.at("allowed_tools").get_to(skill.allowed_tools);
  data.at("output_contract").get_to(skill.output_contract);
  data.at("execution_mode").get_to(skill.execution_mode);
  data.at("routing_contract_json").get_to(skill.routing_contract_json);
  return skill;
}

void PrepareSqlRecovery(sqlite3* sql) {
  if (!sqlite3_get_autocommit(sql)) {
    throw std::runtime_error("canonical skills operation requires SQLite autocommit");
  }
  // Reads can recover pending writes without ControllerStore::Initialize.
  // Foreign-key enforcement is connection-local and is off by default.
  Exec(sql, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL;");
  Statement check(sql, "PRAGMA foreign_keys");
  if (!check.StepRow() || sqlite3_column_int(check.raw(), 0) != 1) {
    throw std::runtime_error("canonical skills recovery requires SQLite foreign keys");
  }
}

void FinishSqlCleanup(sqlite3* sql, rocksdb::DB& rocks) {
  const auto completed = Get(rocks, kSqlCleanupKey);
  if (completed == std::optional<std::string>("1")) return;
  if (completed) {
    throw std::runtime_error("unsupported canonical skills SQL cleanup version");
  }
  if (sqlite_store_support::TableHasColumn(sql, "skills_factory_skills", "content")) {
    throw std::runtime_error("canonical skills SQL migration requires initialization");
  }
  // Also cleans databases already migrated by versions that only dropped the
  // content table. VACUUM removes old bytes in free pages and page slack.
  // The zero journal limit applies if this connection uses a rollback journal.
  Exec(sql, "PRAGMA secure_delete=ON; PRAGMA journal_size_limit=0; VACUUM main;");
  int log_frames = -1;
  int checkpointed_frames = -1;
  const int result = sqlite3_wal_checkpoint_v2(sql, "main", SQLITE_CHECKPOINT_TRUNCATE, &log_frames,
                                               &checkpointed_frames);
  if (result != SQLITE_OK) {
    throw std::runtime_error("canonical skills SQL cleanup is pending: WAL truncation failed: " +
                             std::string(sqlite3_errmsg(sql)));
  }
  // TRUNCATE reports zero frames after success; -1 is used for non-WAL stores
  // such as :memory:. Never clear the requirement after a partial checkpoint.
  if (log_frames > 0 || checkpointed_frames > 0) {
    throw std::runtime_error("canonical skills SQL cleanup is pending: WAL is not empty");
  }
  Check(rocks.Put(DurableWrite(), kSqlCleanupKey, "1"));
}

void RecoverIndex(sqlite3* sql, rocksdb::DB& rocks) {
  PrepareSqlRecovery(sql);
  if (Get(rocks, kVersionKey) != std::optional<std::string>("1")) {
    throw std::runtime_error("canonical skills store has no supported migration marker");
  }
  FinishSqlCleanup(sql, rocks);
  const auto pending = Get(rocks, kPendingKey);
  if (!pending) return;
  const auto operation = json::parse(*pending);
  const auto id = operation.at("id").get<std::string>();
  const bool deleted = operation.at("deleted").get<bool>();
  Exec(sql, "BEGIN IMMEDIATE");
  try {
    if (deleted) {
      // Explicit removal also repairs a retried deletion whose ID is already
      // absent. Both statements and all binding effects must commit together.
      Statement bindings(sql, "DELETE FROM plane_skill_bindings WHERE skill_id = ?1");
      bindings.BindText(1, id);
      bindings.StepDone();
    }
    Statement statement(sql, deleted
                                 ? "DELETE FROM skills_factory_skills WHERE id = ?1"
                                 : "INSERT OR IGNORE INTO skills_factory_skills(id) VALUES(?1)");
    statement.BindText(1, id);
    statement.StepDone();
    Exec(sql, "COMMIT");
  } catch (...) {
    sqlite3_exec(sql, "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
  Check(rocks.Delete(DurableWrite(), kPendingKey));
}

void UpsertSkill(sqlite3* sql, rocksdb::DB& rocks, const SkillsFactorySkillRecord& skill) {
  if (skill.id.find('\0') != std::string::npos) {
    throw std::invalid_argument("canonical skill ID must not contain a null byte");
  }
  auto normalized = skill;
  if (normalized.routing_contract_json.empty()) {
    normalized.routing_contract_json = "{}";
  }
  const auto key = kRecordPrefix + skill.id;
  const auto value = Encode(normalized);
  // Catalog reads seed built-in records repeatedly. Avoid durable writes when
  // the complete record is unchanged; pending ID work was already recovered.
  if (Get(rocks, key) == std::optional<std::string>(value)) {
    return;
  }
  rocksdb::WriteBatch batch;
  batch.Put(key, value);
  batch.Put(kPendingKey, json{{"id", skill.id}, {"deleted", false}}.dump());
  Check(rocks.Write(DurableWrite(), &batch));
  RecoverIndex(sql, rocks);
}

std::vector<SkillsFactorySkillRecord> ReadSkills(rocksdb::DB& rocks) {
  std::vector<SkillsFactorySkillRecord> skills;
  std::unique_ptr<rocksdb::Iterator> iterator(rocks.NewIterator(rocksdb::ReadOptions{}));
  for (iterator->Seek(kRecordPrefix);
       iterator->Valid() && iterator->key().starts_with(kRecordPrefix); iterator->Next()) {
    auto skill = Decode(iterator->value().ToString());
    if (iterator->key().ToString() != kRecordPrefix + skill.id) {
      throw std::runtime_error("canonical skills record ID mismatch");
    }
    skills.push_back(std::move(skill));
  }
  Check(iterator->status());
  std::sort(skills.begin(), skills.end(), [](const auto& left, const auto& right) {
    if (left.group_path != right.group_path) return left.group_path < right.group_path;
    if (left.updated_at != right.updated_at) return left.updated_at > right.updated_at;
    if (left.name != right.name) return left.name < right.name;
    return left.id < right.id;
  });
  return skills;
}

class StoreSession final {
 public:
  StoreSession(sqlite3* sql, const std::filesystem::path& path)
      : lock_(path), db_(OpenStore(path, false)) {
    RecoverIndex(sql, *db_);
  }
  rocksdb::DB& db() { return *db_; }

 private:
  StoreLock lock_;
  std::unique_ptr<rocksdb::DB> db_;  // Close before releasing either lock.
};

std::string ToColumnText(sqlite3_stmt* statement, int column_index) {
  const unsigned char* text = sqlite3_column_text(statement, column_index);
  return text == nullptr ? ""
                         : std::string(reinterpret_cast<const char*>(text),
                                       sqlite3_column_bytes(statement, column_index));
}

std::vector<std::string> DeserializeStringArray(const std::string& json_text) {
  if (json_text.empty()) {
    return {};
  }
  const auto parsed = json::parse(json_text, nullptr, false);
  std::vector<std::string> values;
  if (parsed.is_array()) {
    for (const auto& item : parsed) {
      if (item.is_string()) values.push_back(item.get<std::string>());
    }
  }
  return values;
}

std::string SerializeStringArray(const std::vector<std::string>& values) {
  return json(values).dump();
}

}  // namespace

SkillsFactoryRepository::SkillsFactoryRepository(sqlite3* db) : db_(db) {
  const char* filename = sqlite3_db_filename(db_, "main");
  if (filename != nullptr && *filename != '\0') {
    store_path_ = std::filesystem::canonical(filename).string() + ".skills.rocksdb";
  } else {
    auto pattern = (std::filesystem::temp_directory_path() / "naim-skills-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
      throw std::runtime_error("cannot create temporary canonical skills directory");
    }
    temporary_root_ = pattern;
    store_path_ = temporary_root_ / "skills.rocksdb";
  }
}

SkillsFactoryRepository::~SkillsFactoryRepository() {
  if (!temporary_root_.empty()) {
    std::error_code error;
    std::filesystem::remove_all(temporary_root_, error);
  }
}

void SkillsFactoryRepository::Initialize(const std::function<void()>& initialize_schema) {
  StoreLock lock(store_path_);
  initialize_schema();
  const bool legacy = sqlite_store_support::TableHasColumn(db_, "skills_factory_skills", "content");
  // A removed store still fails closed: without CURRENT the full open runs.
  if (!legacy && std::filesystem::exists(store_path_ / "CURRENT")) {
    std::lock_guard guard(initialized_mutex);
    if (InitializedStores().contains(store_path_.string()))
      return;
  }
  auto rocks = OpenStore(store_path_, legacy);
  const auto version = Get(*rocks, kVersionKey);
  if (version && *version != "1") {
    throw std::runtime_error("unsupported canonical skills store version");
  }
  if (!legacy) {
    RecoverIndex(db_, *rocks);
    RememberInitialized(store_path_);
    return;
  }

  // Rebuild the parent table without firing binding cascades. All DDL and ID
  // copies commit together; a failed copy or verification leaves legacy rows
  // intact.
  PrepareSqlRecovery(db_);
  Exec(db_, "PRAGMA secure_delete=ON; PRAGMA foreign_keys=OFF;");
  try {
    Exec(db_, "BEGIN IMMEDIATE");
    {
      Statement rows(db_, kLegacySelect);
      while (rows.StepRow()) {
        const auto skill = ReadSkillsFactorySkill(rows.raw());
        const auto key = kRecordPrefix + skill.id;
        const auto value = Encode(skill);
        const auto existing = Get(*rocks, key);
        if (existing && *existing != value) {
          throw std::runtime_error("canonical skills migration conflict for " + skill.id);
        }
        if (!existing) {
          Check(rocks->Put(DurableWrite(), key, value));
        }
      }
    }
    // Verify from a new handle, after synchronous WAL writes, before SQL
    // deletion.
    rocks.reset();
    rocks = OpenStore(store_path_, false);
    {
      Statement rows(db_, kLegacySelect);
      while (rows.StepRow()) {
        const auto skill = ReadSkillsFactorySkill(rows.raw());
        if (Get(*rocks, kRecordPrefix + skill.id) != std::optional<std::string>(Encode(skill))) {
          throw std::runtime_error("canonical skills migration verification failed for " +
                                   skill.id);
        }
      }
    }
    // A partial copy may come from an interrupted migration. Do not resurrect
    // rows deleted by an old writer before restart, or silently accept another
    // DB.
    {
      std::unique_ptr<rocksdb::Iterator> iterator(rocks->NewIterator(rocksdb::ReadOptions{}));
      for (iterator->Seek(kRecordPrefix);
           iterator->Valid() && iterator->key().starts_with(kRecordPrefix); iterator->Next()) {
        Statement row(db_, "SELECT 1 FROM skills_factory_skills WHERE id = ?1");
        row.BindText(1, iterator->key().ToString().substr(std::string(kRecordPrefix).size()));
        if (!row.StepRow()) {
          throw std::runtime_error("canonical skills migration found a record absent from SQLite");
        }
      }
      Check(iterator->status());
    }
    Check(rocks->Put(DurableWrite(), kVersionKey, "1"));
    Exec(db_,
         "CREATE TABLE skills_factory_ids_migration(id TEXT PRIMARY KEY);"
         "INSERT INTO skills_factory_ids_migration SELECT id FROM "
         "skills_factory_skills;"
         "DROP TABLE skills_factory_skills;"
         "ALTER TABLE skills_factory_ids_migration RENAME TO "
         "skills_factory_skills;");
    {
      Statement check(db_, "PRAGMA foreign_key_check(plane_skill_bindings)");
      if (check.StepRow()) {
        throw std::runtime_error("canonical skills migration found invalid plane bindings");
      }
    }
    Exec(db_, "COMMIT");
  } catch (...) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
    throw;
  }
  Exec(db_, "PRAGMA foreign_keys=ON");
  RecoverIndex(db_, *rocks);
  RememberInitialized(store_path_);
}

void SkillsFactoryRepository::UpsertSkillsFactorySkill(const SkillsFactorySkillRecord& skill) {
  StoreSession session(db_, store_path_);
  UpsertSkill(db_, session.db(), skill);
}

std::optional<SkillsFactorySkillRecord> SkillsFactoryRepository::LoadSkillsFactorySkill(
    const std::string& skill_id) const {
  StoreSession session(db_, store_path_);
  const auto value = Get(session.db(), kRecordPrefix + skill_id);
  if (!value) {
    return std::nullopt;
  }
  auto skill = Decode(*value);
  if (skill.id != skill_id) {
    throw std::runtime_error("canonical skills record ID mismatch");
  }
  return skill;
}

std::vector<SkillsFactorySkillRecord> SkillsFactoryRepository::LoadSkillsFactorySkills() const {
  StoreSession session(db_, store_path_);
  return ReadSkills(session.db());
}

std::vector<SkillsFactorySkillRecord> SkillsFactoryRepository::UpsertAndLoadSkillsFactorySkills(
    const std::vector<SkillsFactorySkillRecord>& seed_skills) {
  StoreSession session(db_, store_path_);
  for (const auto& skill : seed_skills) UpsertSkill(db_, session.db(), skill);
  return ReadSkills(session.db());
}

std::vector<PlaneSkillCatalogRecord> SkillsFactoryRepository::LoadPlaneSkillCatalog(
    const std::string& plane_name, const std::vector<std::string>& skill_ids) const {
  StoreSession session(db_, store_path_);
  std::vector<PlaneSkillCatalogRecord> records;
  records.reserve(skill_ids.size());
  for (const auto& id : skill_ids) {
    const auto value = Get(session.db(), kRecordPrefix + id);
    if (!value) throw std::runtime_error("skill '" + id + "' not found");
    auto skill = Decode(*value);
    if (skill.id != id) throw std::runtime_error("canonical skills record ID mismatch");
    Statement binding(db_,
        "SELECT plane_name, skill_id, enabled, session_ids_json, naim_links_json, created_at, "
        "updated_at FROM plane_skill_bindings WHERE plane_name = ?1 AND skill_id = ?2");
    binding.BindText(1, plane_name);
    binding.BindText(2, id);
    std::optional<PlaneSkillBindingRecord> record;
    if (binding.StepRow()) record = ReadPlaneSkillBinding(binding.raw());
    records.push_back({std::move(skill), std::move(record)});
  }
  return records;
}

bool SkillsFactoryRepository::DeleteSkillsFactorySkill(const std::string& skill_id) {
  StoreSession session(db_, store_path_);
  if (!Get(session.db(), kRecordPrefix + skill_id)) {
    return false;
  }
  rocksdb::WriteBatch batch;
  batch.Delete(kRecordPrefix + skill_id);
  batch.Put(kPendingKey, json{{"id", skill_id}, {"deleted", true}}.dump());
  Check(session.db().Write(DurableWrite(), &batch));
  RecoverIndex(db_, session.db());
  return true;
}

void SkillsFactoryRepository::UpsertSkillsFactoryGroup(const SkillsFactoryGroupRecord& group) {
  Statement statement(
      db_,
      "INSERT INTO skills_factory_groups(path, created_at, updated_at) VALUES(?1, ?2, ?3) "
      "ON CONFLICT(path) DO UPDATE SET "
      "created_at = excluded.created_at, "
      "updated_at = excluded.updated_at;");
  statement.BindText(1, group.path);
  statement.BindText(2, group.created_at);
  statement.BindText(3, group.updated_at);
  statement.StepDone();
}

std::vector<SkillsFactoryGroupRecord> SkillsFactoryRepository::LoadSkillsFactoryGroups() const {
  Statement statement(
      db_,
      "SELECT path, created_at, updated_at "
      "FROM skills_factory_groups ORDER BY path ASC;");
  std::vector<SkillsFactoryGroupRecord> groups;
  while (statement.StepRow()) {
    groups.push_back(ReadSkillsFactoryGroup(statement.raw()));
  }
  return groups;
}

bool SkillsFactoryRepository::DeleteSkillsFactoryGroup(const std::string& path) {
  Statement statement(
      db_,
      "DELETE FROM skills_factory_groups WHERE path = ?1;");
  statement.BindText(1, path);
  statement.StepDone();
  return sqlite3_changes(db_) == 1;
}

void SkillsFactoryRepository::UpsertPlaneSkillBinding(const PlaneSkillBindingRecord& binding) {
  StoreSession session(db_, store_path_);
  Statement statement(
      db_,
      "INSERT INTO plane_skill_bindings("
      "plane_name, skill_id, enabled, session_ids_json, naim_links_json, created_at, updated_at"
      ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7) "
      "ON CONFLICT(plane_name, skill_id) DO UPDATE SET "
      "enabled = excluded.enabled, "
      "session_ids_json = excluded.session_ids_json, "
      "naim_links_json = excluded.naim_links_json, "
      "created_at = excluded.created_at, "
      "updated_at = excluded.updated_at;");
  statement.BindText(1, binding.plane_name);
  statement.BindText(2, binding.skill_id);
  statement.BindInt(3, binding.enabled ? 1 : 0);
  statement.BindText(4, SerializeStringArray(binding.session_ids));
  statement.BindText(5, SerializeStringArray(binding.naim_links));
  statement.BindText(6, binding.created_at);
  statement.BindText(7, binding.updated_at);
  statement.StepDone();
}

std::optional<PlaneSkillBindingRecord> SkillsFactoryRepository::LoadPlaneSkillBinding(
    const std::string& plane_name,
    const std::string& skill_id) const {
  StoreSession session(db_, store_path_);
  Statement statement(
      db_,
      "SELECT plane_name, skill_id, enabled, session_ids_json, naim_links_json, created_at, "
      "updated_at "
      "FROM plane_skill_bindings WHERE plane_name = ?1 AND skill_id = ?2;");
  statement.BindText(1, plane_name);
  statement.BindText(2, skill_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadPlaneSkillBinding(statement.raw());
}

std::vector<PlaneSkillBindingRecord> SkillsFactoryRepository::LoadPlaneSkillBindings(
    const std::optional<std::string>& plane_name,
    const std::optional<std::string>& skill_id) const {
  StoreSession session(db_, store_path_);
  std::string sql =
      "SELECT plane_name, skill_id, enabled, session_ids_json, naim_links_json, created_at, "
      "updated_at FROM plane_skill_bindings";
  int bind_index = 1;
  bool has_where = false;
  if (plane_name.has_value()) {
    sql += " WHERE plane_name = ?" + std::to_string(bind_index++);
    has_where = true;
  }
  if (skill_id.has_value()) {
    sql += has_where ? " AND " : " WHERE ";
    sql += "skill_id = ?" + std::to_string(bind_index++);
  }
  sql += " ORDER BY plane_name ASC, updated_at DESC, skill_id ASC;";

  Statement statement(db_, sql);
  bind_index = 1;
  if (plane_name.has_value()) {
    statement.BindText(bind_index++, *plane_name);
  }
  if (skill_id.has_value()) {
    statement.BindText(bind_index++, *skill_id);
  }

  std::vector<PlaneSkillBindingRecord> bindings;
  while (statement.StepRow()) {
    bindings.push_back(ReadPlaneSkillBinding(statement.raw()));
  }
  return bindings;
}

bool SkillsFactoryRepository::DeletePlaneSkillBinding(
    const std::string& plane_name,
    const std::string& skill_id) {
  StoreSession session(db_, store_path_);
  Statement statement(
      db_,
      "DELETE FROM plane_skill_bindings WHERE plane_name = ?1 AND skill_id = ?2;");
  statement.BindText(1, plane_name);
  statement.BindText(2, skill_id);
  statement.StepDone();
  return sqlite3_changes(db_) == 1;
}

int SkillsFactoryRepository::DeletePlaneSkillBindingsForSkill(const std::string& skill_id) {
  StoreSession session(db_, store_path_);
  Statement statement(
      db_,
      "DELETE FROM plane_skill_bindings WHERE skill_id = ?1;");
  statement.BindText(1, skill_id);
  statement.StepDone();
  return sqlite3_changes(db_);
}

SkillsFactorySkillRecord SkillsFactoryRepository::ReadSkillsFactorySkill(sqlite3_stmt* statement) {
  SkillsFactorySkillRecord skill;
  skill.id = ToColumnText(statement, 0);
  skill.name = ToColumnText(statement, 1);
  skill.group_path = ToColumnText(statement, 2);
  skill.description = ToColumnText(statement, 3);
  skill.content = ToColumnText(statement, 4);
  const auto read_array = [&](int column) {
    return json::parse(ToColumnText(statement, column)).get<std::vector<std::string>>();
  };
  skill.match_terms = read_array(5);
  skill.internal = sqlite3_column_int(statement, 6) != 0;
  skill.created_at = ToColumnText(statement, 7);
  skill.updated_at = ToColumnText(statement, 8);
  skill.match_patterns = read_array(9);
  skill.tool_groups = read_array(10);
  skill.allowed_tools = read_array(11);
  skill.output_contract = ToColumnText(statement, 12);
  skill.execution_mode = ToColumnText(statement, 13);
  skill.routing_contract_json = ToColumnText(statement, 14);
  return skill;
}

SkillsFactoryGroupRecord SkillsFactoryRepository::ReadSkillsFactoryGroup(sqlite3_stmt* statement) {
  SkillsFactoryGroupRecord group;
  group.path = ToColumnText(statement, 0);
  group.created_at = ToColumnText(statement, 1);
  group.updated_at = ToColumnText(statement, 2);
  return group;
}

PlaneSkillBindingRecord SkillsFactoryRepository::ReadPlaneSkillBinding(sqlite3_stmt* statement) {
  PlaneSkillBindingRecord binding;
  binding.plane_name = ToColumnText(statement, 0);
  binding.skill_id = ToColumnText(statement, 1);
  binding.enabled = sqlite3_column_int(statement, 2) != 0;
  binding.session_ids = DeserializeStringArray(ToColumnText(statement, 3));
  binding.naim_links = DeserializeStringArray(ToColumnText(statement, 4));
  binding.created_at = ToColumnText(statement, 5);
  binding.updated_at = ToColumnText(statement, 6);
  return binding;
}

}  // namespace naim
