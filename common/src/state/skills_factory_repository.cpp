#include "naim/state/skills_factory_repository.h"

#if defined(_WIN32)
#include "../platform/windows_private_path_security.h"
#include "naim/core/windows_private_directory.h"
#include "naim/security/crypto_utils.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <boost/interprocess/sync/file_lock.hpp>
#endif

#include <rocksdb/db.h>
#include <rocksdb/table.h>
#include <rocksdb/write_batch.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

#include "naim/state/skill_record_codec.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {
namespace {

using Statement = SqliteStatement;
using nlohmann::json;
using sqlite_store_support::Exec;

constexpr const char* kSkillPrefix = "skill:";
constexpr const char* kVersionPrefix = "version:";
constexpr const char* kPackagePrefix = "package:";
constexpr const char* kVersionKey = "meta:version";
constexpr const char* kPendingKey = "meta:pending";
constexpr const char* kSqlCleanupKey = "meta:sqlite_cleanup";
constexpr const char* kFormat = "2";
// Separates the skill ID from the version number in version keys. Skill IDs
// must not contain it, so the key order groups the versions of one skill.
constexpr char kKeySeparator = '\x1f';

// Serialize threads and separate connections in this process. A single mutex
// avoids an unbounded registry of paths.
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

#if defined(_WIN32)
using WindowsHandle = std::unique_ptr<void, decltype(&CloseHandle)>;

WindowsHandle OpenPrivateStorePath(const std::filesystem::path& path, bool directory,
                                   bool create) {
  const auto error = [&path](const char* action, DWORD status) {
    return std::system_error(static_cast<int>(status), std::system_category(),
                             action + std::string(": ") + path.string());
  };
  detail::WindowsPrivatePathSecurity security(directory);
  if (directory && create && !CreateDirectoryW(path.c_str(), security.attributes())) {
    const auto status = GetLastError();
    if (status != ERROR_ALREADY_EXISTS) {
      throw error("cannot create canonical skills directory", status);
    }
  }
  // The directory handle must read its ACL and list children for ACL propagation.
  const DWORD access = directory
      ? FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | READ_CONTROL | WRITE_DAC
      : GENERIC_READ | GENERIC_WRITE | READ_CONTROL | WRITE_DAC;
  const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT |
                      (directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL);
  HANDLE raw = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           security.attributes(), !directory && create ? OPEN_ALWAYS : OPEN_EXISTING,
                           flags, nullptr);
  if (raw == INVALID_HANDLE_VALUE) {
    throw error("cannot open canonical skills path", GetLastError());
  }
  WindowsHandle opened(raw, CloseHandle);
  BY_HANDLE_FILE_INFORMATION metadata{};
  if (!GetFileInformationByHandle(opened.get(), &metadata)) {
    throw error("cannot inspect canonical skills path", GetLastError());
  }
  const bool is_directory = (metadata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if ((metadata.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      is_directory != directory || (!directory && metadata.nNumberOfLinks != 1)) {
    throw std::runtime_error("invalid canonical skills path: " + path.string());
  }
  security.Apply(opened.get());
  return opened;
}
#endif

class StoreLock final {
 public:
  explicit StoreLock(const std::filesystem::path& path)
      : thread_lock_(repository_mutex, std::defer_lock) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (!thread_lock_.try_lock_until(deadline)) {
      throw std::runtime_error("timed out waiting for canonical skills thread lock");
    }
#if defined(_WIN32)
    auto lock_path = path;
    lock_path += ".lock";
    handle_ = OpenPrivateStorePath(lock_path, false, true);
#else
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
#endif
    while (!TryLock()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        throw std::runtime_error("timed out waiting for canonical skills file lock");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#if !defined(_WIN32)
    locked_ = true;
#endif
  }

  ~StoreLock() {
#if !defined(_WIN32)
    if (locked_) {
      lock_->unlock();
    }
#endif
  }

 private:
  bool TryLock() {
#if defined(_WIN32)
    OVERLAPPED range{};
    if (LockFileEx(handle_.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                   0, MAXDWORD, MAXDWORD, &range)) {
      return true;
    }
    const DWORD status = GetLastError();
    if (status == ERROR_LOCK_VIOLATION) {
      return false;
    }
    throw std::system_error(static_cast<int>(status), std::system_category(),
                            "cannot acquire canonical skills file lock");
#else
    return lock_->try_lock();
#endif
  }

  std::unique_lock<std::timed_mutex> thread_lock_;
#if defined(_WIN32)
  WindowsHandle handle_{nullptr, CloseHandle};
#else
  std::unique_ptr<boost::interprocess::file_lock> lock_;
  bool locked_ = false;
#endif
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
#if defined(_WIN32)
  const auto directory = OpenPrivateStorePath(path, true, create);
#else
  if (create && ::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
    throw std::runtime_error("cannot create canonical skills directory: " + path.string());
  }
  struct stat info{};
  if (::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
      ::chmod(path.c_str(), 0700) != 0) {
    throw std::runtime_error("cannot access private canonical skills directory: " + path.string());
  }
#endif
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

void RequireKeyText(const std::string& value, const char* name) {
  for (const char character : value) {
    if (static_cast<unsigned char>(character) < 0x20) {
      throw std::invalid_argument(std::string("canonical skills ") + name +
                                  " must not contain control characters");
    }
  }
  if (value.empty()) {
    throw std::invalid_argument(std::string("canonical skills ") + name + " is empty");
  }
}

std::string SkillKey(const std::string& skill_id) { return kSkillPrefix + skill_id; }

std::string VersionPrefix(const std::string& skill_id) {
  return kVersionPrefix + skill_id + kKeySeparator;
}

std::string VersionKey(const std::string& skill_id, int version) {
  if (version <= 0 || version > 999999999) {
    throw std::invalid_argument("canonical skill version must be 1 to 999999999");
  }
  char number[16];
  std::snprintf(number, sizeof(number), "%010d", version);
  return VersionPrefix(skill_id) + number;
}

std::string PackageKey(const std::string& sha256) { return kPackagePrefix + sha256; }

// The immutable part of a stored version: all fields except the review.
json WithoutReview(json version) {
  for (const char* field : {"review_status", "review_checks", "review_reason",
                            "review_problems_json", "tests_json", "reviewed_at"}) {
    version.erase(field);
  }
  return version;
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
  // Removes the bytes of skill content that SQLite stored before the RocksDB
  // store. VACUUM removes old bytes in free pages and page slack. The zero
  // journal limit applies if this connection uses a rollback journal.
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

// Applies the pending SQLite ID index change that a RocksDB batch recorded.
void RecoverIndex(sqlite3* sql, rocksdb::DB& rocks) {
  PrepareSqlRecovery(sql);
  if (Get(rocks, kVersionKey) != std::optional<std::string>(kFormat)) {
    throw std::runtime_error("canonical skills store has no supported format marker");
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
      // absent. All statements and all binding effects must commit together.
      Statement bindings(sql, "DELETE FROM plane_skill_bindings WHERE skill_id = ?1");
      bindings.BindText(1, id);
      bindings.StepDone();
      Statement blocks(sql, "DELETE FROM skill_model_blocks WHERE skill_id = ?1");
      blocks.BindText(1, id);
      blocks.StepDone();
      Statement grants(sql, "DELETE FROM skill_egress_grants WHERE skill_id = ?1");
      grants.BindText(1, id);
      grants.StepDone();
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

// Format 1 kept one text record per skill. Each record becomes a skill with
// one approved instructions version. Other format 1 fields have no place in
// the new model and are dropped.
void MigrateFormat1(rocksdb::DB& rocks) {
  rocksdb::WriteBatch batch;
  std::unique_ptr<rocksdb::Iterator> iterator(rocks.NewIterator(rocksdb::ReadOptions{}));
  for (iterator->Seek(kSkillPrefix);
       iterator->Valid() && iterator->key().starts_with(kSkillPrefix); iterator->Next()) {
    const auto old = json::parse(iterator->value().ToString());
    if (old.at("version").get<int>() != 1) {
      throw std::runtime_error("unsupported canonical skills format 1 record");
    }
    SkillsFactorySkillRecord skill;
    skill.id = old.at("id").get<std::string>();
    if (iterator->key().ToString() != SkillKey(skill.id)) {
      throw std::runtime_error("canonical skills record ID mismatch");
    }
    RequireKeyText(skill.id, "skill ID");
    skill.name = old.value("name", skill.id);
    skill.group_path = old.value("group_path", "");
    skill.internal = old.value("internal", false);
    skill.current_version = 1;
    skill.created_at = old.value("created_at", "");
    skill.updated_at = old.value("updated_at", "");
    const auto description = old.value("description", "");
    const auto content = old.value("content", "");
    SkillVersionRecord version;
    version.skill_id = skill.id;
    version.version = 1;
    version.kind = "instructions";
    version.usage = description.empty() ? content
                    : content.empty()   ? description
                                        : description + "\n\n" + content;
    version.author_json = json{{"createdIn", "migration"}}.dump();
    version.review_status = "approved";
    version.review_checks = {"migrated"};
    version.created_at = skill.created_at;
    version.reviewed_at = skill.updated_at;
    batch.Put(SkillKey(skill.id), EncodeSkillRecord(skill).dump());
    batch.Put(VersionKey(skill.id, 1), EncodeSkillVersion(version).dump());
  }
  Check(iterator->status());
  batch.Put(kVersionKey, kFormat);
  Check(rocks.Write(DurableWrite(), &batch));
}

template <typename Record, typename Decode>
std::vector<Record> ReadRange(rocksdb::DB& rocks, const std::string& prefix, Decode decode) {
  std::vector<Record> records;
  std::unique_ptr<rocksdb::Iterator> iterator(rocks.NewIterator(rocksdb::ReadOptions{}));
  for (iterator->Seek(prefix); iterator->Valid() && iterator->key().starts_with(prefix);
       iterator->Next()) {
    records.push_back(decode(iterator->key().ToString(), iterator->value().ToString()));
  }
  Check(iterator->status());
  return records;
}

std::vector<SkillsFactorySkillRecord> ReadSkills(rocksdb::DB& rocks) {
  auto skills = ReadRange<SkillsFactorySkillRecord>(
      rocks, kSkillPrefix, [](const std::string& key, const std::string& value) {
        auto skill = DecodeSkillRecord(json::parse(value));
        if (key != SkillKey(skill.id)) {
          throw std::runtime_error("canonical skills record ID mismatch");
        }
        return skill;
      });
  std::sort(skills.begin(), skills.end(), [](const auto& left, const auto& right) {
    if (left.group_path != right.group_path) return left.group_path < right.group_path;
    if (left.updated_at != right.updated_at) return left.updated_at > right.updated_at;
    if (left.name != right.name) return left.name < right.name;
    return left.id < right.id;
  });
  return skills;
}

std::vector<SkillVersionRecord> ReadVersions(rocksdb::DB& rocks, const std::string& prefix) {
  return ReadRange<SkillVersionRecord>(
      rocks, prefix, [](const std::string& key, const std::string& value) {
        auto version = DecodeSkillVersion(json::parse(value));
        if (key != VersionKey(version.skill_id, version.version)) {
          throw std::runtime_error("canonical skill version key mismatch");
        }
        return version;
      });
}

std::optional<SkillVersionRecord> ReadVersion(rocksdb::DB& rocks, const std::string& skill_id,
                                              int version) {
  const auto value = Get(rocks, VersionKey(skill_id, version));
  if (!value) return std::nullopt;
  auto record = DecodeSkillVersion(json::parse(*value));
  if (record.skill_id != skill_id || record.version != version) {
    throw std::runtime_error("canonical skill version key mismatch");
  }
  return record;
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
#if defined(_WIN32)
    const auto suffix = naim::ComputeSha256Hex(naim::RandomTokenBase64(16)).substr(0, 32);
    temporary_root_ = std::filesystem::temp_directory_path() / ("naim-skills-" + suffix);
    CreateWindowsPrivateDirectory(temporary_root_);
#else
    auto pattern = (std::filesystem::temp_directory_path() / "naim-skills-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
      throw std::runtime_error("cannot create temporary canonical skills directory");
    }
    temporary_root_ = pattern;
#endif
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
  if (sqlite_store_support::TableHasColumn(db_, "skills_factory_skills", "content")) {
    throw std::runtime_error(
        "canonical skills are still in SQLite; move them to RocksDB with a release from "
        "before 2026-11 first");
  }
  // A removed store still fails closed: without CURRENT the full open runs.
  if (std::filesystem::exists(store_path_ / "CURRENT")) {
    std::lock_guard guard(initialized_mutex);
    if (InitializedStores().contains(store_path_.string())) {
      return;
    }
  }
  auto rocks = OpenStore(store_path_, true);
  const auto version = Get(*rocks, kVersionKey);
  if (!version) {
    // A new store. A store without the marker but with records is damaged.
    std::unique_ptr<rocksdb::Iterator> iterator(rocks->NewIterator(rocksdb::ReadOptions{}));
    iterator->SeekToFirst();
    if (iterator->Valid()) {
      throw std::runtime_error("canonical skills store has records but no format marker");
    }
    Check(iterator->status());
    Check(rocks->Put(DurableWrite(), kVersionKey, kFormat));
  } else if (*version == "1") {
    MigrateFormat1(*rocks);
  } else if (*version != kFormat) {
    throw std::runtime_error("unsupported canonical skills store version");
  }
  RecoverIndex(db_, *rocks);
  RememberInitialized(store_path_);
}

void SkillsFactoryRepository::SaveSkill(const SkillsFactorySkillRecord& skill,
                                        const std::vector<SkillVersionRecord>& versions,
                                        const std::vector<SkillPackageBlob>& packages) {
  RequireKeyText(skill.id, "skill ID");
  StoreSession session(db_, store_path_);
  auto& rocks = session.db();
  rocksdb::WriteBatch batch;
  batch.Put(SkillKey(skill.id), EncodeSkillRecord(skill).dump());
  for (const auto& version : versions) {
    if (version.skill_id != skill.id) {
      throw std::invalid_argument("canonical skill version belongs to another skill");
    }
    const auto key = VersionKey(version.skill_id, version.version);
    const auto encoded = EncodeSkillVersion(version);
    // A version is immutable except its review fields. A write with the
    // number of an existing version must not replace its content.
    if (const auto existing = Get(rocks, key)) {
      if (WithoutReview(json::parse(*existing)) != WithoutReview(encoded)) {
        throw std::runtime_error("version " + std::to_string(version.version) + " of skill '" +
                                 version.skill_id + "' already exists with other content");
      }
    }
    batch.Put(key, encoded.dump());
  }
  for (const auto& package : packages) {
    RequireKeyText(package.sha256, "package hash");
    // Blobs are content addressed: an existing blob has the same bytes.
    if (!Get(rocks, PackageKey(package.sha256))) {
      batch.Put(PackageKey(package.sha256), package.content);
    }
  }
  if (!Get(rocks, SkillKey(skill.id))) {
    batch.Put(kPendingKey, json{{"id", skill.id}, {"deleted", false}}.dump());
  }
  Check(rocks.Write(DurableWrite(), &batch));
  RecoverIndex(db_, rocks);
}

std::optional<SkillsFactorySkillRecord> SkillsFactoryRepository::LoadSkill(
    const std::string& skill_id) const {
  StoreSession session(db_, store_path_);
  const auto value = Get(session.db(), SkillKey(skill_id));
  if (!value) {
    return std::nullopt;
  }
  auto skill = DecodeSkillRecord(json::parse(*value));
  if (skill.id != skill_id) {
    throw std::runtime_error("canonical skills record ID mismatch");
  }
  return skill;
}

std::vector<SkillsFactorySkillRecord> SkillsFactoryRepository::LoadSkills() const {
  StoreSession session(db_, store_path_);
  return ReadSkills(session.db());
}

std::optional<SkillVersionRecord> SkillsFactoryRepository::LoadVersion(
    const std::string& skill_id, int version) const {
  StoreSession session(db_, store_path_);
  return ReadVersion(session.db(), skill_id, version);
}

std::vector<SkillVersionRecord> SkillsFactoryRepository::LoadVersions(
    const std::string& skill_id) const {
  StoreSession session(db_, store_path_);
  return ReadVersions(session.db(), VersionPrefix(skill_id));
}

std::vector<SkillVersionRecord> SkillsFactoryRepository::LoadAllVersions() const {
  StoreSession session(db_, store_path_);
  return ReadVersions(session.db(), kVersionPrefix);
}

std::optional<SkillPackageBlob> SkillsFactoryRepository::LoadPackage(
    const std::string& sha256) const {
  StoreSession session(db_, store_path_);
  const auto value = Get(session.db(), PackageKey(sha256));
  if (!value) return std::nullopt;
  return SkillPackageBlob{sha256, *value};
}

std::vector<PlaneSkillCatalogRecord> SkillsFactoryRepository::LoadPlaneSkillCatalog(
    const std::string& plane_name, const std::vector<std::string>& skill_ids) const {
  StoreSession session(db_, store_path_);
  std::vector<PlaneSkillCatalogRecord> records;
  records.reserve(skill_ids.size());
  for (const auto& id : skill_ids) {
    const auto value = Get(session.db(), SkillKey(id));
    // A desired state can still name a skill that a concurrent delete
    // removed. One missing skill must not hide the rest of the catalog.
    if (!value) continue;
    auto skill = DecodeSkillRecord(json::parse(*value));
    if (skill.id != id) throw std::runtime_error("canonical skills record ID mismatch");
    std::optional<SkillVersionRecord> current;
    if (skill.current_version > 0) {
      current = ReadVersion(session.db(), id, skill.current_version);
    }
    Statement binding(db_,
        "SELECT plane_name, skill_id, enabled, session_ids_json, naim_links_json, "
        "allowed_effects_json, created_at, "
        "updated_at FROM plane_skill_bindings WHERE plane_name = ?1 AND skill_id = ?2");
    binding.BindText(1, plane_name);
    binding.BindText(2, id);
    std::optional<PlaneSkillBindingRecord> record;
    if (binding.StepRow()) record = ReadPlaneSkillBinding(binding.raw());
    records.push_back({std::move(skill), std::move(current), std::move(record)});
  }
  return records;
}

bool SkillsFactoryRepository::DeleteSkill(const std::string& skill_id) {
  StoreSession session(db_, store_path_);
  auto& rocks = session.db();
  if (!Get(rocks, SkillKey(skill_id))) {
    return false;
  }
  rocksdb::WriteBatch batch;
  batch.Delete(SkillKey(skill_id));
  std::set<std::string> released;
  for (const auto& version : ReadVersions(rocks, VersionPrefix(skill_id))) {
    batch.Delete(VersionKey(skill_id, version.version));
    if (!version.package_sha256.empty()) released.insert(version.package_sha256);
  }
  for (const auto& version : ReadVersions(rocks, kVersionPrefix)) {
    if (version.skill_id != skill_id) released.erase(version.package_sha256);
  }
  for (const auto& sha256 : released) batch.Delete(PackageKey(sha256));
  batch.Put(kPendingKey, json{{"id", skill_id}, {"deleted", true}}.dump());
  Check(rocks.Write(DurableWrite(), &batch));
  RecoverIndex(db_, rocks);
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
      "plane_name, skill_id, enabled, session_ids_json, naim_links_json, created_at, updated_at, "
      "allowed_effects_json"
      ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
      "ON CONFLICT(plane_name, skill_id) DO UPDATE SET "
      "enabled = excluded.enabled, "
      "session_ids_json = excluded.session_ids_json, "
      "naim_links_json = excluded.naim_links_json, "
      "allowed_effects_json = excluded.allowed_effects_json, "
      "created_at = excluded.created_at, "
      "updated_at = excluded.updated_at;");
  statement.BindText(1, binding.plane_name);
  statement.BindText(2, binding.skill_id);
  statement.BindInt(3, binding.enabled ? 1 : 0);
  statement.BindText(4, SerializeStringArray(binding.session_ids));
  statement.BindText(5, SerializeStringArray(binding.naim_links));
  statement.BindText(6, binding.created_at);
  statement.BindText(7, binding.updated_at);
  statement.BindText(8, SerializeStringArray(binding.allowed_effects));
  statement.StepDone();
}

std::optional<PlaneSkillBindingRecord> SkillsFactoryRepository::LoadPlaneSkillBinding(
    const std::string& plane_name,
    const std::string& skill_id) const {
  StoreSession session(db_, store_path_);
  Statement statement(
      db_,
      "SELECT plane_name, skill_id, enabled, session_ids_json, naim_links_json, "
        "allowed_effects_json, created_at, "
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
      "SELECT plane_name, skill_id, enabled, session_ids_json, naim_links_json, "
        "allowed_effects_json, created_at, "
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
  binding.allowed_effects = DeserializeStringArray(ToColumnText(statement, 5));
  binding.created_at = ToColumnText(statement, 6);
  binding.updated_at = ToColumnText(statement, 7);
  return binding;
}

}  // namespace naim
