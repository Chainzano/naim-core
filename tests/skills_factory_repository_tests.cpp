#include <rocksdb/db.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <boost/interprocess/sync/file_lock.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/sqlite_store_support.h"

extern char** environ;
namespace fs = std::filesystem;

namespace {
using naim::ControllerStore;
using naim::SkillsFactorySkillRecord;
using naim::sqlite_store_support::Exec;

void Expect(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

template <typename Function>
void ExpectFailure(Function function, const std::string& message) {
  bool failed = false;
  try {
    function();
  } catch (const std::exception&) {
    failed = true;
  }
  Expect(failed, message);
}

class Sql final {
 public:
  explicit Sql(const fs::path& path) {
    Expect(sqlite3_open(path.c_str(), &db_) == SQLITE_OK, "open test SQLite");
    sqlite3_busy_timeout(db_, 10000);
  }
  ~Sql() { sqlite3_close(db_); }
  sqlite3* get() { return db_; }
  int Count(const std::string& sql) {
    naim::SqliteStatement query(db_, sql);
    Expect(query.StepRow(), "count result");
    return sqlite3_column_int(query.raw(), 0);
  }

 private:
  sqlite3* db_ = nullptr;
};

class Temp final {
 public:
  Temp() {
    auto pattern = (fs::temp_directory_path() / "canonical-skills-tests-XXXXXX").string();
    Expect(::mkdtemp(pattern.data()) != nullptr, "create test directory");
    path = pattern;
  }
  ~Temp() {
    std::error_code error;
    fs::remove_all(path, error);
  }
  fs::path path;
};

SkillsFactorySkillRecord Record(const std::string& id) {
  SkillsFactorySkillRecord skill;
  skill.id = id;
  skill.name = "Skill Ω";
  skill.group_path = "tools/core";
  skill.description = "Description\nwith two lines";
  skill.content = "# Skill\nUse tools.\n";
  skill.match_terms = {"alpha", "β", "alpha"};
  skill.internal = true;
  skill.created_at = "2026-09-01T10:00:00Z";
  skill.updated_at = "2026-09-20T10:00:00Z";
  skill.match_patterns = {"^alpha$", "β.*"};
  skill.tool_groups = {"files", "network"};
  skill.allowed_tools = {"read_file", "find"};
  skill.output_contract = "report-v1";
  skill.execution_mode = "script";
  skill.routing_contract_json = "{ \"route\": \"tools\" }";
  return skill;
}

void Equal(const SkillsFactorySkillRecord& actual, const SkillsFactorySkillRecord& expected) {
  Expect(actual.id == expected.id && actual.name == expected.name &&
             actual.group_path == expected.group_path &&
             actual.description == expected.description && actual.content == expected.content &&
             actual.match_terms == expected.match_terms && actual.internal == expected.internal &&
             actual.created_at == expected.created_at && actual.updated_at == expected.updated_at &&
             actual.match_patterns == expected.match_patterns &&
             actual.tool_groups == expected.tool_groups &&
             actual.allowed_tools == expected.allowed_tools &&
             actual.output_contract == expected.output_contract &&
             actual.execution_mode == expected.execution_mode &&
             actual.routing_contract_json == expected.routing_contract_json,
         "all canonical fields round trip");
}

fs::path RocksPath(const fs::path& sql) { return sql.string() + ".skills.rocksdb"; }

std::unique_ptr<rocksdb::DB> Rocks(const fs::path& sql) {
  std::unique_ptr<rocksdb::DB> db;
  rocksdb::Options options;
  options.create_if_missing = true;
  const auto status = rocksdb::DB::Open(options, RocksPath(sql).string(), &db);
  Expect(status.ok(), status.ToString());
  return db;
}

void SeedLegacy(const fs::path& path, bool binding = true) {
  Sql sql(path);
  // The oldest supported schema lacks the later array and contract columns.
  Exec(sql.get(),
       "CREATE TABLE skills_factory_skills("
       "id TEXT PRIMARY KEY, name TEXT NOT NULL, description TEXT NOT NULL,"
       "content TEXT NOT NULL, created_at TEXT NOT NULL, updated_at TEXT NOT "
       "NULL);");
  Exec(sql.get(),
       "INSERT INTO skills_factory_skills "
       "VALUES('legacy','Legacy','Description',"
       "'# Legacy skill','created','updated');");
  if (binding) {
    // Populate a valid plane without invoking the new migration.
    Exec(sql.get(),
         "CREATE TABLE planes(name TEXT PRIMARY KEY, shared_disk_name TEXT NOT "
         "NULL,"
         "generation INTEGER NOT NULL DEFAULT 1, applied_generation INTEGER "
         "NOT NULL DEFAULT 0,"
         "rebalance_iteration INTEGER NOT NULL DEFAULT 0, state TEXT NOT NULL,"
         "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);"
         "INSERT INTO planes(name,shared_disk_name,state) "
         "VALUES('plane','','ready');"
         "CREATE TABLE plane_skill_bindings(plane_name TEXT NOT NULL,skill_id "
         "TEXT NOT NULL,"
         "enabled INTEGER NOT NULL DEFAULT 1,session_ids_json TEXT NOT NULL "
         "DEFAULT '[]',"
         "naim_links_json TEXT NOT NULL DEFAULT '[]',created_at TEXT NOT NULL "
         "DEFAULT '',"
         "updated_at TEXT NOT NULL DEFAULT '',PRIMARY KEY(plane_name,skill_id),"
         "FOREIGN KEY(plane_name) REFERENCES planes(name) ON DELETE CASCADE,"
         "FOREIGN KEY(skill_id) REFERENCES skills_factory_skills(id) ON DELETE "
         "CASCADE);"
         "INSERT INTO plane_skill_bindings "
         "VALUES('plane','legacy',0,'[\"session\"]',"
         "'[\"naim://test\"]','created','updated');");
  }
}

void TestCrud(const fs::path& root) {
  const auto path = root / "crud.sqlite";
  auto expected = Record("primary");
  expected.content += std::string("binary\0text", 11);
  {
    ControllerStore controller(path.string());
    controller.Initialize();
    ControllerStore factory(path.string());
    factory.Initialize();
    struct stat info{};
    Expect(::stat(RocksPath(path).c_str(), &info) == 0 && (info.st_mode & 0777) == 0700,
           "canonical directory permissions are 0700");
    const auto lock_path = RocksPath(path).string() + ".lock";
    Expect(::stat(lock_path.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600,
           "canonical lock permissions are 0600");
    controller.UpsertSkillsFactorySkill(expected);
    Equal(*factory.LoadSkillsFactorySkill(expected.id), expected);
    expected.name = "Updated";
    expected.allowed_tools.push_back("write_file");
    factory.UpsertSkillsFactorySkill(expected);
    Equal(*controller.LoadSkillsFactorySkill(expected.id), expected);
    auto a = Record("a");
    a.group_path = "a";
    a.updated_at = "2026-01";
    auto b = a;
    b.id = "b";
    b.updated_at = "2026-02";
    b.name = "B";
    auto c = b;
    c.id = "c";
    c.name = "A";
    auto d = c;
    d.id = "d";
    for (const auto& skill : {a, b, c, d}) controller.UpsertSkillsFactorySkill(skill);
    const auto records = factory.LoadSkillsFactorySkills();
    Expect(records.size() == 5 && records[0].id == "c" && records[1].id == "d" &&
               records[2].id == "b" && records[3].id == "a",
           "legacy sort order");
    controller.UpsertSkillsFactoryGroup({"a", "created", "updated"});
    Expect(factory.LoadSkillsFactoryGroups().size() == 1, "SQLite group metadata");
    Expect(factory.DeleteSkillsFactorySkill("a"), "delete existing skill");
    Expect(!controller.DeleteSkillsFactorySkill("a"), "delete missing skill");
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM "
                     "pragma_table_info('skills_factory_skills')") == 1,
           "SQLite contains only skill IDs");
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills") == 4, "ID index tracks CRUD");
  }
  {
    ControllerStore restarted(path.string());
    restarted.Initialize();
    Equal(*restarted.LoadSkillsFactorySkill(expected.id), expected);
    Expect(!restarted.LoadSkillsFactorySkill("a"), "deletion survives restart");
    restarted.Initialize();
    Equal(*restarted.LoadSkillsFactorySkill(expected.id), expected);
    const auto temporarily_moved = root / "initialized-rocks";
    fs::rename(RocksPath(path), temporarily_moved);
    ExpectFailure([&] { restarted.LoadSkillsFactorySkills(); },
                  "initialized reads fail closed if RocksDB is removed");
    ExpectFailure([&] { restarted.UpsertSkillsFactorySkill(Record("lost")); },
                  "initialized writes cannot recreate missing RocksDB");
    Expect(!fs::exists(RocksPath(path)), "missing RocksDB was not recreated");
    fs::rename(temporarily_moved, RocksPath(path));
  }
  const auto moved = root / "saved-rocks";
  fs::rename(RocksPath(path), moved);
  ExpectFailure(
      [&] {
        ControllerStore store(path.string());
        store.Initialize();
      },
      "missing canonical database must fail without SQLite fallback");
  fs::rename(moved, RocksPath(path));
}

void TestMigration(const fs::path& root) {
  const auto path = root / "legacy.sqlite";
  SeedLegacy(path);
  {
    ControllerStore store(path.string());
    store.Initialize();
    const auto skill = store.LoadSkillsFactorySkill("legacy");
    Expect(skill && skill->content == "# Legacy skill" && skill->routing_contract_json == "{}",
           "oldest schema migrates with defaults");
    const auto binding = store.LoadPlaneSkillBinding("plane", "legacy");
    Expect(binding && !binding->enabled &&
               binding->session_ids == std::vector<std::string>{"session"} &&
               binding->naim_links == std::vector<std::string>{"naim://test"},
           "migration preserves binding fields");
  }
  ControllerStore store(path.string());
  store.Initialize();
  Expect(store.LoadSkillsFactorySkills().size() == 1, "migration is idempotent");
  Expect(store.DeleteSkillsFactorySkill("legacy"), "delete migrated record");
  Expect(store.LoadPlaneSkillBindings().empty(), "delete still cascades to bindings");
  store.Initialize();
  Expect(store.LoadSkillsFactorySkills().empty(), "migration cannot resurrect deleted records");
}

void TestMigrationFailure(const fs::path& root) {
  const auto path = root / "failed.sqlite";
  SeedLegacy(path);
  {
    Sql sql(path);
    Exec(sql.get(),
         "INSERT INTO plane_skill_bindings(plane_name,skill_id) "
         "VALUES('plane','missing');");
  }
  // This fails after durable copying and table replacement, before SQL commit.
  ExpectFailure(
      [&] {
        ControllerStore store(path.string());
        store.Initialize();
      },
      "invalid binding must roll back migration");
  {
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills WHERE "
                     "content='# Legacy skill'") == 1,
           "failed migration preserves original row");
    Expect(sql.Count("SELECT count(*) FROM plane_skill_bindings") == 2,
           "failed migration preserves bindings");
    Exec(sql.get(), "DELETE FROM plane_skill_bindings WHERE skill_id='missing';");
  }
  {
    auto rocks = Rocks(path);
    std::string value;
    Expect(rocks->Get(rocksdb::ReadOptions{}, "skill:legacy", &value).ok(),
           "durable partial copy exists");
    auto record = nlohmann::json::parse(value);
    record["content"] = "conflict";
    rocksdb::WriteOptions options;
    options.sync = true;
    Expect(rocks->Put(options, "skill:legacy", record.dump()).ok(), "inject conflicting copy");
  }
  ExpectFailure(
      [&] {
        ControllerStore store(path.string());
        store.Initialize();
      },
      "conflicting migration must fail without overwrite");
  {
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills WHERE "
                     "content='# Legacy skill'") == 1,
           "conflict preserves SQLite source");
    auto rocks = Rocks(path);
    std::string value;
    Expect(rocks->Get(rocksdb::ReadOptions{}, "skill:legacy", &value).ok(), "read conflict");
    auto record = nlohmann::json::parse(value);
    record["content"] = "# Legacy skill";
    Expect(rocks->Put(rocksdb::WriteOptions{}, "skill:legacy", record.dump()).ok(),
           "restore copied content");
  }
  ControllerStore store(path.string());
  store.Initialize();
  Expect(store.LoadSkillsFactorySkill("legacy")->content == "# Legacy skill",
         "resume verified copy");

  const auto blocked = root / "blocked.sqlite";
  SeedLegacy(blocked, false);
  {
    std::ofstream file(RocksPath(blocked));
    file << "not a directory";
  }
  ExpectFailure(
      [&] {
        ControllerStore failed(blocked.string());
        failed.Initialize();
      },
      "open failure stops migration");
  Sql original(blocked);
  Expect(original.Count("SELECT count(*) FROM skills_factory_skills WHERE "
                        "content='# Legacy skill'") == 1,
         "open failure preserves source row");
}

void TestFullMigration(const fs::path& root) {
  const auto path = root / "full-legacy.sqlite";
  SeedLegacy(path, false);
  {
    std::ofstream blocked(RocksPath(path));
  }
  ExpectFailure(
      [&] {
        ControllerStore store(path.string());
        store.Initialize();
      },
      "prepare legacy columns");
  fs::remove(RocksPath(path));
  auto expected = Record("legacy");
  {
    Sql sql(path);
    naim::SqliteStatement update(sql.get(),
                                 "UPDATE skills_factory_skills SET name=?1, group_path=?2, "
                                 "description=?3, content=?4, "
                                 "match_terms_json=?5, internal=?6, created_at=?7, "
                                 "updated_at=?8, match_patterns_json=?9, "
                                 "tool_groups_json=?10, allowed_tools_json=?11, "
                                 "output_contract=?12, skill_execution_mode=?13, "
                                 "routing_contract_json=?14 WHERE id='legacy'");
    update.BindText(1, expected.name);
    update.BindText(2, expected.group_path);
    update.BindText(3, expected.description);
    update.BindText(4, expected.content);
    update.BindText(5, nlohmann::json(expected.match_terms).dump());
    update.BindInt(6, expected.internal ? 1 : 0);
    update.BindText(7, expected.created_at);
    update.BindText(8, expected.updated_at);
    update.BindText(9, nlohmann::json(expected.match_patterns).dump());
    update.BindText(10, nlohmann::json(expected.tool_groups).dump());
    update.BindText(11, nlohmann::json(expected.allowed_tools).dump());
    update.BindText(12, expected.output_contract);
    update.BindText(13, expected.execution_mode);
    update.BindText(14, expected.routing_contract_json);
    update.StepDone();
    Exec(sql.get(), "UPDATE skills_factory_skills SET match_terms_json='[1]'");
  }
  ExpectFailure(
      [&] {
        ControllerStore store(path.string());
        store.Initialize();
      },
      "malformed legacy arrays must not silently lose fields");
  {
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills WHERE "
                     "match_terms_json='[1]'") == 1,
           "invalid record remains intact");
    naim::SqliteStatement repair(sql.get(), "UPDATE skills_factory_skills SET match_terms_json=?1");
    repair.BindText(1, nlohmann::json(expected.match_terms).dump());
    repair.StepDone();
  }
  {
    ControllerStore store(path.string());
    store.Initialize();
    Equal(*store.LoadSkillsFactorySkill("legacy"), expected);
    Expect(fs::exists(RocksPath(path) / "CURRENT"), "RocksDB CURRENT exists after migration");
  }
  ControllerStore restarted(path.string());
  restarted.Initialize();
  Equal(*restarted.LoadSkillsFactorySkill("legacy"), expected);
}

// A second controller store of the same path does not open RocksDB again:
// its manifest stays the same.
void TestInitializeOpensOnce(const fs::path& root) {
  const auto path = root / "initialize-once.sqlite";
  {
    ControllerStore store(path.string());
    store.Initialize();
  }
  const auto manifest = [&] {
    std::ifstream current(RocksPath(path) / "CURRENT");
    std::string name;
    std::getline(current, name);
    return name;
  };
  const auto first = manifest();
  for (int i = 0; i < 5; ++i) {
    ControllerStore store(path.string());
    store.Initialize();
  }
  Expect(!first.empty() && manifest() == first,
         "store initialization opened RocksDB again");
  ControllerStore reader(path.string());
  reader.Initialize();
  reader.UpsertSkillsFactorySkill(Record("once"));
  Equal(*reader.LoadSkillsFactorySkill("once"), Record("once"));
}
void TestRecovery(const fs::path& root) {
  const auto path = root / "recovery.sqlite";
  {
    ControllerStore store(path.string());
    store.Initialize();
    Sql sql(path);
    Exec(sql.get(),
         "CREATE TRIGGER fail_insert BEFORE INSERT ON skills_factory_skills "
         "BEGIN SELECT RAISE(ABORT,'injected index failure'); END;");
    ExpectFailure([&] { store.UpsertSkillsFactorySkill(Record("recovered")); },
                  "injected insert failure");
    Exec(sql.get(), "DROP TRIGGER fail_insert;");
  }
  {
    ControllerStore restarted(path.string());
    restarted.Initialize();
    Equal(*restarted.LoadSkillsFactorySkill("recovered"), Record("recovered"));
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills WHERE "
                     "id='recovered'") == 1,
           "restart replays pending insert");
    Exec(sql.get(),
         "CREATE TRIGGER fail_delete BEFORE DELETE ON skills_factory_skills "
         "BEGIN SELECT RAISE(ABORT,'injected index failure'); END;");
    ExpectFailure([&] { restarted.DeleteSkillsFactorySkill("recovered"); },
                  "injected delete failure");
    Exec(sql.get(), "DROP TRIGGER fail_delete;");
  }
  ControllerStore restarted(path.string());
  restarted.Initialize();
  Expect(!restarted.LoadSkillsFactorySkill("recovered"), "restart replays pending delete");
  Sql sql(path);
  Expect(sql.Count("SELECT count(*) FROM skills_factory_skills") == 0,
         "replayed delete removes ID");
}

bool HasRocksKey(const fs::path& path, const std::string& key) {
  auto rocks = Rocks(path);
  std::string value;
  const auto status = rocks->Get(rocksdb::ReadOptions{}, key, &value);
  Expect(status.ok() || status.IsNotFound(), "read durable migration/recovery marker");
  return status.ok();
}

void TestReadOnlyRecovery(const fs::path& root) {
  const auto path = root / "read-recovery.sqlite";
  SeedLegacy(path);
  {
    ControllerStore store(path.string());
    store.Initialize();
    Sql sql(path);
    Exec(sql.get(),
         "CREATE TRIGGER fail_id_delete BEFORE DELETE ON skills_factory_skills "
         "BEGIN SELECT RAISE(ABORT,'injected ID deletion failure'); END;");
    ExpectFailure([&] { store.DeleteSkillsFactorySkill("legacy"); },
                  "interrupt canonical deletion");
    Expect(sql.Count("SELECT count(*) FROM plane_skill_bindings") == 1,
           "binding removal rolls back when ID deletion fails");
    Expect(HasRocksKey(path, "meta:pending"), "failed deletion keeps durable pending operation");
    Exec(sql.get(),
         "DROP TRIGGER fail_id_delete;"
         "CREATE TRIGGER fail_binding_delete BEFORE DELETE ON plane_skill_bindings "
         "BEGIN SELECT RAISE(ABORT,'injected binding failure'); END;");
  }
  {
    // This is the response-preparation path: a fresh connection, no Initialize.
    ControllerStore reader(path.string());
    ExpectFailure([&] { reader.LoadSkillsFactorySkill("legacy"); },
                  "read recovery must fail if binding deletion fails");
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills") == 1 &&
               sql.Count("SELECT count(*) FROM plane_skill_bindings") == 1,
           "failed recovery preserves both SQL tables");
    Expect(HasRocksKey(path, "meta:pending"), "binding failure cannot clear pending operation");
    Exec(sql.get(), "DROP TRIGGER fail_binding_delete;");
  }
  {
    ControllerStore reader(path.string());
    Expect(!reader.LoadSkillsFactorySkill("legacy"), "fresh read completes pending deletion");
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills") == 0 &&
               sql.Count("SELECT count(*) FROM plane_skill_bindings") == 0,
           "read recovery removes ID and binding");
    Expect(sql.Count("SELECT count(*) FROM pragma_foreign_key_check") == 0,
           "read recovery leaves no foreign-key violations");
    Expect(!HasRocksKey(path, "meta:pending"), "completed recovery clears pending operation");
  }
  ControllerStore restarted(path.string());
  restarted.Initialize();
  Expect(restarted.LoadPlaneSkillBindings().empty(), "no orphan binding after initialization");

  // Retry must repair bindings even when a previous faulty writer removed the ID.
  {
    Sql sql(path);
    Exec(sql.get(),
         "INSERT INTO plane_skill_bindings(plane_name,skill_id) VALUES('plane','legacy');");
    auto rocks = Rocks(path);
    rocksdb::WriteOptions options;
    options.sync = true;
    Expect(rocks->Put(options, "meta:pending", R"({"id":"legacy","deleted":true})").ok(),
           "stage deletion retry with absent ID");
  }
  ControllerStore reader(path.string());
  Expect(!reader.LoadSkillsFactorySkill("legacy"), "retry absent ID deletion");
  Sql sql(path);
  Expect(sql.Count("SELECT count(*) FROM pragma_foreign_key_check") == 0 &&
             sql.Count("SELECT count(*) FROM plane_skill_bindings") == 0,
         "absent ID retry also removes dependent bindings");
}

bool FileContains(const fs::path& path, const std::string& marker) {
  if (!fs::exists(path)) return false;
  std::ifstream file(path, std::ios::binary);
  Expect(file.good(), "open active database file for byte scan");
  const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  return bytes.find(marker) != std::string::npos;
}

void ExpectCleanSqlFiles(const fs::path& path, const std::string& marker) {
  for (const auto* suffix : {"", "-wal", "-journal", "-shm"}) {
    Expect(!FileContains(path.string() + suffix, marker),
           "legacy content marker remains in active SQLite file: " + std::string(suffix));
  }
  Sql sql(path);
  Expect(sql.Count("PRAGMA freelist_count") == 0, "cleanup removes free pages");
}

void TestSqlContentCleanup(const fs::path& root) {
  const std::string marker = "PRIVATE_CANONICAL_CONTENT_837bc19e_LONG_SENTINEL";
  std::string content;
  for (int i = 0; i < 1600; ++i) content += marker;
  for (const bool block_reader : {false, true}) {
    const auto path = root / (block_reader ? "cleanup-reader.sqlite" : "cleanup.sqlite");
    SeedLegacy(path, false);
    Sql sql(path);  // Keep the WAL open while checking active files.
    Exec(sql.get(),
         "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; PRAGMA secure_delete=OFF;");
    {
      naim::SqliteStatement update(sql.get(), "UPDATE skills_factory_skills SET content=?1");
      update.BindText(1, content);
      update.StepDone();
    }
    Expect(sqlite3_wal_checkpoint_v2(sql.get(), "main", SQLITE_CHECKPOINT_TRUNCATE, nullptr,
                                     nullptr) == SQLITE_OK,
           "seed content in main SQL file");
    Exec(sql.get(), "UPDATE skills_factory_skills SET content=content || 'tail'");
    Expect(FileContains(path, marker), "test main SQL file contains sentinel before migration");
    Expect(FileContains(path.string() + "-wal", marker),
           "test WAL contains sentinel before migration");
    auto pinned = std::make_unique<Sql>(path);
    if (block_reader) {
      Exec(pinned->get(), "BEGIN");
      Expect(pinned->Count("SELECT count(*) FROM skills_factory_skills") == 1,
             "pin old reader snapshot");
    }
    ControllerStore store(path.string());
    if (block_reader) {
      ExpectFailure([&] { store.Initialize(); }, "reader must prevent cleanup completion");
      Expect(!HasRocksKey(path, "meta:sqlite_cleanup"), "blocked cleanup has no completion marker");
      Expect(sql.Count("SELECT count(*) FROM pragma_table_info('skills_factory_skills')") == 1,
             "logical migration can commit before physical cleanup");
      {
        auto rocks = Rocks(path);
        std::string copied;
        Expect(rocks->Get(rocksdb::ReadOptions{}, "skill:legacy", &copied).ok() &&
                   nlohmann::json::parse(copied).at("content") == content + "tail",
               "blocked cleanup retains complete canonical copy");
      }
      ControllerStore reader(path.string());
      ExpectFailure([&] { reader.LoadSkillsFactorySkill("legacy"); },
                    "fresh read cannot bypass pending cleanup");
      Expect(!HasRocksKey(path, "meta:sqlite_cleanup"),
             "failed retry still leaves cleanup pending");
      Exec(pinned->get(), "COMMIT");
    }
    pinned.reset();
    store.Initialize();
    ExpectCleanSqlFiles(path, marker);
    Expect(HasRocksKey(path, "meta:sqlite_cleanup"),
           "cleanup marker follows successful truncation");
    Expect(store.LoadSkillsFactorySkill("legacy")->content == content + "tail",
           "cleanup preserves canonical content");
    ExpectCleanSqlFiles(path, marker);
    {
      ControllerStore restarted(path.string());
      Expect(restarted.LoadSkillsFactorySkill("legacy")->content == content + "tail",
             "direct read after restart preserves canonical content");
      restarted.Initialize();
      ExpectCleanSqlFiles(path, marker);
    }

    // Reproduce 69b89c5's already-migrated state: ID-only schema, stale content
    // on free pages, and no cleanup marker. Recovery must work without Initialize.
    Exec(sql.get(), "PRAGMA secure_delete=OFF; CREATE TABLE retired_skill_copy(content TEXT);");
    {
      naim::SqliteStatement insert(sql.get(), "INSERT INTO retired_skill_copy VALUES(?1)");
      insert.BindText(1, content);
      insert.StepDone();
    }
    Exec(sql.get(), "DROP TABLE retired_skill_copy;");
    Expect(sqlite3_wal_checkpoint_v2(sql.get(), "main", SQLITE_CHECKPOINT_TRUNCATE, nullptr,
                                     nullptr) == SQLITE_OK,
           "persist old free-page bytes");
    Expect(FileContains(path, marker), "pre-fix fixture retains retired content bytes");
    {
      auto rocks = Rocks(path);
      rocksdb::WriteOptions options;
      options.sync = true;
      Expect(rocks->Delete(options, "meta:sqlite_cleanup").ok(),
             "simulate old migration marker state");
    }
    ControllerStore old_store_reader(path.string());
    Expect(old_store_reader.LoadSkillsFactorySkill("legacy")->content == content + "tail",
           "old migration cleanup through direct read");
    ExpectCleanSqlFiles(path, marker);
  }
}

void TestCatalogBatchRecovery(const fs::path& root) {
  const auto path = root / "catalog-batch-recovery.sqlite";
  ControllerStore store(path.string());
  store.Initialize();
  const auto first = Record("seed-a");
  const auto second = Record("seed-b");
  const auto third = Record("seed-c");
  Sql sql(path);
  Exec(sql.get(), "CREATE TRIGGER fail_seed BEFORE INSERT ON skills_factory_skills "
                 "WHEN NEW.id='seed-b' BEGIN SELECT RAISE(ABORT,'injected seed failure'); END;");
  ExpectFailure([&] { store.UpsertAndLoadSkillsFactorySkills({first, second, third}); },
                "partial seed batch reports SQL index failure");
  Expect(HasRocksKey(path, "meta:pending"), "partial seed batch keeps durable recovery work");
  Exec(sql.get(), "DROP TRIGGER fail_seed;");
  ControllerStore fresh(path.string());
  const auto recovered = fresh.UpsertAndLoadSkillsFactorySkills({first, second, third});
  Expect(recovered.size() == 3, "seed batch retry restores all records without duplicates");
  Equal(recovered[0], first);
  Equal(recovered[1], second);
  Equal(recovered[2], third);
  Expect(!HasRocksKey(path, "meta:pending"), "seed batch completes index recovery");
  const auto unchanged = fresh.UpsertAndLoadSkillsFactorySkills({first, second, third});
  for (std::size_t i = 0; i < unchanged.size(); ++i) Equal(unchanged[i], recovered[i]);
  ExpectFailure([&] { fresh.LoadPlaneSkillCatalog("plane", {first.id, "missing"}); },
                "selected catalog does not silently omit missing records");
  const auto moved = root / "catalog-batch-saved-rocks";
  fs::rename(RocksPath(path), moved);
  ExpectFailure([&] { fresh.UpsertAndLoadSkillsFactorySkills({first}); },
                "seed batch cannot recreate missing canonical database");
  ExpectFailure([&] { fresh.LoadPlaneSkillCatalog("plane", {first.id}); },
                "selected catalog fails closed if canonical database disappears");
  Expect(!fs::exists(RocksPath(path)), "batch APIs do not recreate missing storage");
  fs::rename(moved, RocksPath(path));
}

void TestMemory() {
  ControllerStore first(":memory:");
  first.Initialize();
  ControllerStore second(":memory:");
  second.Initialize();
  first.UpsertSkillsFactorySkill(Record("private"));
  Expect(!second.LoadSkillsFactorySkill("private"),
         "memory stores have separate temporary RocksDB paths");
  first.Initialize();
  Equal(*first.LoadSkillsFactorySkill("private"), Record("private"));
  {
    ControllerStore third(":memory:");
    third.Initialize();
    third.UpsertSkillsFactorySkill(Record("private"));
  }
  Equal(*first.LoadSkillsFactorySkill("private"), Record("private"));
}

pid_t Spawn(const std::string& executable, const std::string& mode, const fs::path& path,
            const std::string& index) {
  std::vector<std::string> arguments{executable, mode, path.string(), index};
  std::vector<char*> raw;
  for (auto& argument : arguments) raw.push_back(argument.data());
  raw.push_back(nullptr);
  pid_t pid = 0;
  Expect(posix_spawn(&pid, executable.c_str(), nullptr, nullptr, raw.data(), environ) == 0,
         "spawn storage process");
  return pid;
}

void Wait(pid_t pid) {
  int status = 0;
  Expect(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
         "storage child succeeds");
}

void AwaitFile(const fs::path& path) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (!fs::exists(path)) {
    Expect(std::chrono::steady_clock::now() < deadline, "process barrier timeout");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void Worker(const fs::path& path, const std::string& index) {
  AwaitFile(path.string() + ".start");
  ControllerStore store(path.string());
  store.Initialize();
  for (int i = 0; i < 12; ++i) {
    auto skill = Record(index + "-" + std::to_string(i));
    const auto seeded = store.UpsertAndLoadSkillsFactorySkills({skill});
    Expect(!seeded.empty(), "concurrent seed-and-list result");
    Equal(*store.LoadSkillsFactorySkill(skill.id), skill);
    skill.content = "updated by " + index;
    store.UpsertSkillsFactorySkill(skill);
    Equal(*store.LoadSkillsFactorySkill(skill.id), skill);
    const auto selected = store.LoadPlaneSkillCatalog("unbound-plane", {skill.id});
    Expect(selected.size() == 1 && !selected[0].binding, "concurrent selected catalog");
    Equal(selected[0].skill, skill);
    if (i % 2 == 0) {
      Expect(store.DeleteSkillsFactorySkill(skill.id), "concurrent delete");
      Expect(!store.LoadSkillsFactorySkill(skill.id), "concurrent missing read");
    }
  }
}

void TestThreads(const fs::path& root) {
  const auto path = root / "threads.sqlite";
  {
    ControllerStore store(path.string());
    store.Initialize();
  }
  {
    std::ofstream barrier(path.string() + ".start");
  }
  std::exception_ptr failures[2];
  std::thread first([&] {
    try {
      Worker(path, "first");
    } catch (...) {
      failures[0] = std::current_exception();
    }
  });
  std::thread second([&] {
    try {
      Worker(path, "second");
    } catch (...) {
      failures[1] = std::current_exception();
    }
  });
  first.join();
  second.join();
  for (const auto& failure : failures) {
    if (failure) std::rethrow_exception(failure);
  }
  ControllerStore store(path.string());
  store.Initialize();
  Expect(store.LoadSkillsFactorySkills().size() == 12,
         "same-process connections serialize RocksDB handles");
}

void CatalogWriter(const fs::path& path) {
  ControllerStore store(path.string());
  auto skill = Record("legacy");
  skill.content = "changed by another process";
  store.UpsertSkillsFactorySkill(skill);
  store.UpsertPlaneSkillBinding({"plane", "legacy", true, {"new-session"}, {"new-link"}, "", "new-time"});
  store.DeleteSkillsFactorySkill("obsolete");
  store.UpsertSkillsFactorySkill(Record("new-record"));
}

void TestCatalogProcessFreshness(const fs::path& root, const std::string& executable) {
  const auto path = root / "catalog-process-freshness.sqlite";
  SeedLegacy(path);
  ControllerStore reader(path.string());
  reader.Initialize();
  reader.UpsertSkillsFactorySkill(Record("obsolete"));
  const auto seed = Record("builtin-seed");
  const auto before = reader.UpsertAndLoadSkillsFactorySkills({seed});
  const auto selected_before = reader.LoadPlaneSkillCatalog("plane", {"obsolete", "legacy", "legacy"});
  Expect(selected_before.size() == 3 && selected_before[0].skill.id == "obsolete" &&
         !selected_before[0].binding && selected_before[1].skill.id == "legacy" &&
         selected_before[2].skill.id == "legacy" && !selected_before[1].binding->enabled,
         "selected batch preserves requested order, duplicates and binding defaults");
  // The reader object and returned data stay alive while a different process
  // writes. A retained RocksDB handle or lock would block this writer.
  Wait(Spawn(executable, "--catalog-writer", path, "0"));
  const auto after = reader.UpsertAndLoadSkillsFactorySkills({seed});
  bool found_new = false;
  bool found_updated = false;
  for (const auto& skill : after) {
    Expect(skill.id != "obsolete", "next catalog observes cross-process deletion");
    if (skill.id == "new-record") found_new = true;
    if (skill.id == "legacy") found_updated = skill.content == "changed by another process";
  }
  Expect(found_new && found_updated && before.size() == after.size(),
         "next catalog observes cross-process create and update");
  const auto selected_after = reader.LoadPlaneSkillCatalog("plane", {"legacy"});
  Expect(selected_after[0].skill.content == "changed by another process" &&
         selected_after[0].binding->enabled &&
         selected_after[0].binding->session_ids == std::vector<std::string>{"new-session"} &&
         selected_after[0].binding->naim_links == std::vector<std::string>{"new-link"},
         "next selected catalog observes current canonical and binding fields");
  Expect(selected_before[1].skill.content == "# Legacy skill",
         "previous result remains a value snapshot after its handle is closed");
}

void TestProcesses(const fs::path& root, const std::string& executable) {
  const auto path = root / "processes.sqlite";
  SeedLegacy(path, false);
  std::vector<pid_t> children;
  for (int i = 0; i < 3; ++i)
    children.push_back(Spawn(executable, "--worker", path, std::to_string(i)));
  {
    std::ofstream barrier(path.string() + ".start");
  }
  for (const auto pid : children) Wait(pid);
  ControllerStore store(path.string());
  store.Initialize();
  Expect(store.LoadSkillsFactorySkills().size() == 19,
         "concurrent migration and CRUD retain exact record count");
  for (int process = 0; process < 3; ++process) {
    for (int i = 0; i < 12; ++i) {
      const auto skill =
          store.LoadSkillsFactorySkill(std::to_string(process) + "-" + std::to_string(i));
      Expect(skill.has_value() == (i % 2 != 0), "cross-process deletion is durable");
      if (skill)
        Expect(skill->content == "updated by " + std::to_string(process),
               "cross-process update is durable");
    }
  }
  const auto locker = Spawn(executable, "--lock", path, "0");
  AwaitFile(path.string() + ".locked");
  const auto start = std::chrono::steady_clock::now();
  ExpectFailure([&] { store.UpsertAndLoadSkillsFactorySkills({}); },
                "catalog batch lock has a bounded wait");
  const auto elapsed = std::chrono::steady_clock::now() - start;
  Expect(elapsed >= std::chrono::seconds(9) && elapsed < std::chrono::seconds(12),
         "lock deadline is ten seconds");
  Wait(locker);
  Expect(store.LoadSkillsFactorySkills().size() == 19, "store works after lock release");
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 4 && std::string(argv[1]) == "--catalog-writer") {
      CatalogWriter(argv[2]);
      return 0;
    }
    if (argc == 4 && std::string(argv[1]) == "--worker") {
      Worker(argv[2], argv[3]);
      return 0;
    }
    if (argc == 4 && std::string(argv[1]) == "--lock") {
      const auto lock_path = RocksPath(argv[2]).string() + ".lock";
      boost::interprocess::file_lock lock(lock_path.c_str());
      lock.lock();
      {
        std::ofstream ready(std::string(argv[2]) + ".locked");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(11500));
      lock.unlock();
      return 0;
    }
    Temp temp;
    if (argc == 2 && std::string(argv[1]) == "--recovery-regression") {
      TestReadOnlyRecovery(temp.path);
      return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--cleanup-regression") {
      TestSqlContentCleanup(temp.path);
      return 0;
    }
    TestReadOnlyRecovery(temp.path);
    TestSqlContentCleanup(temp.path);
    TestCrud(temp.path);
    TestMigration(temp.path);
    TestMigrationFailure(temp.path);
    TestFullMigration(temp.path);
    TestRecovery(temp.path);
    TestInitializeOpensOnce(temp.path);
    TestMemory();
    TestCatalogBatchRecovery(temp.path);
    TestCatalogProcessFreshness(temp.path, fs::canonical(argv[0]).string());
    TestThreads(temp.path);
    TestProcesses(temp.path, fs::canonical(argv[0]).string());
    std::cout << "canonical SkillsFactory storage tests passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "canonical SkillsFactory storage tests: " << error.what() << '\n';
    return 1;
  }
}
