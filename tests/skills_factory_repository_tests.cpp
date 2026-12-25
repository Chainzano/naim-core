#include <rocksdb/db.h>

#if defined(_WIN32)
#include <reproc++/reproc.hpp>

#include "naim/core/windows_private_directory.h"
#include "naim/security/crypto_utils.h"
#else
#include <spawn.h>
#include <sys/wait.h>
#endif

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

#if !defined(_WIN32)
extern char** environ;
#endif
namespace fs = std::filesystem;

namespace {
using naim::ControllerStore;
using naim::SkillPackageBlob;
using naim::SkillsFactorySkillRecord;
using naim::SkillVersionRecord;
using naim::sqlite_store_support::Exec;
using nlohmann::json;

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
    Expect(sqlite3_open(path.string().c_str(), &db_) == SQLITE_OK, "open test SQLite");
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
#if defined(_WIN32)
    const auto suffix = naim::ComputeSha256Hex(naim::RandomTokenBase64(16)).substr(0, 32);
    path = fs::temp_directory_path() / ("canonical-skills-tests-" + suffix);
    naim::CreateWindowsPrivateDirectory(path);
#else
    auto pattern = (fs::temp_directory_path() / "canonical-skills-tests-XXXXXX").string();
    Expect(::mkdtemp(pattern.data()) != nullptr, "create test directory");
    path = pattern;
#endif
  }
  ~Temp() {
    std::error_code error;
    fs::remove_all(path, error);
  }
  fs::path path;
};

SkillsFactorySkillRecord Skill(const std::string& id, int current_version = 0) {
  SkillsFactorySkillRecord skill;
  skill.id = id;
  skill.name = "Skill Ω";
  skill.group_path = "tools/core";
  skill.internal = true;
  skill.current_version = current_version;
  skill.created_at = "2026-11-26T10:00:00Z";
  skill.updated_at = "2026-11-26T11:00:00Z";
  return skill;
}

SkillVersionRecord Program(const std::string& skill_id, int version,
                           const std::string& package_sha256) {
  SkillVersionRecord record;
  record.skill_id = skill_id;
  record.version = version;
  record.kind = "program";
  record.usage = "## Когда применять\nДля таблиц.\n";
  record.extends = naim::SkillVersionRef{"table-read", 2};
  record.entrypoint = "skill:CsvReportSkill";
  record.runtime_json = R"({"python":"3.13","libraries":"naim-skill-libs-2026.11"})";
  record.input_schema_json = R"({"type":"object"})";
  record.output_schema_json = R"({"type":"object","required":["total"]})";
  record.effects = {"read"};
  record.ctx_groups = std::vector<std::string>{"files"};
  record.limits_json = R"({"timeout_ms":30000})";
  record.package_files = {{"skill.py", std::string(64, 'a'), 120},
                          {"tests/test_skill.py", std::string(64, 'b'), 80}};
  record.package_sha256 = package_sha256;
  record.tests_json = R"({"passed":true,"total":2})";
  record.author_json = R"({"model":"inkling-2-mini","createdIn":"background"})";
  record.review_status = "draft";
  record.review_checks = {"syntax", "imports"};
  record.review_problems_json = "[]";
  record.created_at = "2026-11-26T10:30:00Z";
  return record;
}

SkillPackageBlob Package(const std::string& sha256, const std::string& marker) {
  return {sha256, json{{"files", {{{"path", "skill.py"}, {"contentBase64", marker}}}}}.dump()};
}

void EqualVersion(const SkillVersionRecord& actual, const SkillVersionRecord& expected) {
  Expect(actual.skill_id == expected.skill_id && actual.version == expected.version &&
             actual.kind == expected.kind && actual.usage == expected.usage &&
             actual.extends.has_value() == expected.extends.has_value() &&
             (!actual.extends || (actual.extends->skill_id == expected.extends->skill_id &&
                                  actual.extends->version == expected.extends->version)) &&
             actual.entrypoint == expected.entrypoint &&
             actual.runtime_json == expected.runtime_json &&
             actual.input_schema_json == expected.input_schema_json &&
             actual.output_schema_json == expected.output_schema_json &&
             actual.effects == expected.effects && actual.ctx_groups == expected.ctx_groups &&
             actual.limits_json == expected.limits_json &&
             actual.package_files.size() == expected.package_files.size() &&
             actual.package_files[0].path == expected.package_files[0].path &&
             actual.package_files[0].sha256 == expected.package_files[0].sha256 &&
             actual.package_files[0].size == expected.package_files[0].size &&
             actual.package_sha256 == expected.package_sha256 &&
             actual.tests_json == expected.tests_json &&
             actual.author_json == expected.author_json &&
             actual.review_status == expected.review_status &&
             actual.review_checks == expected.review_checks &&
             actual.review_reason == expected.review_reason &&
             actual.review_problems_json == expected.review_problems_json &&
             actual.created_at == expected.created_at &&
             actual.reviewed_at == expected.reviewed_at,
         "all version fields round trip");
}

void EqualSkill(const SkillsFactorySkillRecord& actual, const SkillsFactorySkillRecord& expected) {
  Expect(actual.id == expected.id && actual.name == expected.name &&
             actual.group_path == expected.group_path && actual.internal == expected.internal &&
             actual.current_version == expected.current_version &&
             actual.blocked_reason == expected.blocked_reason &&
             actual.created_at == expected.created_at && actual.updated_at == expected.updated_at,
         "all skill fields round trip");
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

bool HasRocksKey(const fs::path& path, const std::string& key) {
  auto rocks = Rocks(path);
  std::string value;
  const auto status = rocks->Get(rocksdb::ReadOptions{}, key, &value);
  Expect(status.ok() || status.IsNotFound(), "read durable recovery marker");
  return status.ok();
}

void AddPlane(const fs::path& path) {
  Sql sql(path);
  Exec(sql.get(), "INSERT INTO planes(name,shared_disk_name,state) VALUES('plane','','ready');");
}

void TestCrud(const fs::path& root) {
  const auto path = root / "crud.sqlite";
  ControllerStore store(path.string());
  store.Initialize();
  AddPlane(path);
  const std::string sha_a(64, '1');
  const std::string sha_b(64, '2');
  auto draft = Program("csv-report", 1, sha_a);
  store.SaveSkillsFactorySkill(Skill("csv-report"), {draft}, {Package(sha_a, "A")});
  EqualSkill(*store.LoadSkillsFactorySkill("csv-report"), Skill("csv-report"));
  EqualVersion(*store.LoadSkillVersion("csv-report", 1), draft);
  Expect(!store.LoadSkillVersion("csv-report", 2), "missing version is absent");
  Expect(store.LoadSkillPackage(sha_a)->content == Package(sha_a, "A").content,
         "package blob round trips");

  // Approval changes only the review fields and moves the current version.
  auto approved = draft;
  approved.review_status = "approved";
  approved.review_checks = {"syntax", "imports", "tests"};
  approved.reviewed_at = "2026-11-26T10:40:00Z";
  auto second = Program("csv-report", 2, sha_b);
  second.review_status = "rejected";
  second.review_reason = "tests failed";
  store.SaveSkillsFactorySkill(Skill("csv-report", 1), {approved, second},
                               {Package(sha_b, "B")});
  const auto versions = store.LoadSkillVersions("csv-report");
  Expect(versions.size() == 2 && versions[0].version == 1 && versions[1].version == 2,
         "versions are ordered by number");
  EqualVersion(versions[0], approved);
  EqualVersion(versions[1], second);
  EqualSkill(*store.LoadSkillsFactorySkill("csv-report"), Skill("csv-report", 1));

  // Version keys of another skill with a common ID prefix do not mix.
  store.SaveSkillsFactorySkill(Skill("csv"), {Program("csv", 1, sha_a)}, {});
  Expect(store.LoadSkillVersions("csv").size() == 1, "prefix IDs keep separate versions");
  Expect(store.LoadAllSkillVersions().size() == 3, "all versions are listed");

  store.UpsertPlaneSkillBinding({"plane", "csv-report", false, {"s"}, {"naim://x"}, "c", "u"});
  const auto catalog = store.LoadPlaneSkillCatalog("plane", {"csv-report", "csv"});
  Expect(catalog.size() == 2 && catalog[0].current && catalog[0].current->version == 1 &&
             catalog[0].binding && !catalog[0].binding->enabled && !catalog[1].current &&
             !catalog[1].binding,
         "plane catalog has current versions and bindings");
  Expect(store.LoadPlaneSkillCatalog("plane", {"missing", "csv"}).size() == 1,
         "catalog skips a missing skill and keeps the others");
  auto overwrite = Program("csv-report", 2, sha_b);
  overwrite.usage = "other content";
  ExpectFailure([&] { store.SaveSkillsFactorySkill(Skill("csv-report", 1), {overwrite}, {}); },
                "a version with the same number and other content is refused");
  auto reviewed = second;
  reviewed.review_status = "revoked";
  reviewed.tests_json = R"({"passed":false})";
  store.SaveSkillsFactorySkill(Skill("csv-report", 1), {reviewed}, {});
  Expect(store.LoadSkillVersion("csv-report", 2)->review_status == "revoked",
         "review fields of an existing version can change");

  // sha_a is used by "csv" too, so deleting "csv-report" keeps it.
  Expect(store.DeleteSkillsFactorySkill("csv-report"), "delete existing skill");
  Expect(!store.DeleteSkillsFactorySkill("csv-report"), "delete missing skill");
  Expect(store.LoadSkillVersions("csv-report").empty(), "delete removes versions");
  Expect(store.LoadSkillPackage(sha_a).has_value(), "shared package stays");
  Expect(!store.LoadSkillPackage(sha_b).has_value(), "unused package is deleted");
  Expect(store.LoadPlaneSkillBindings("plane").empty(), "delete removes bindings");
  Sql sql(path);
  Expect(sql.Count("SELECT count(*) FROM skills_factory_skills") == 1, "ID index follows");
  ExpectFailure([&] { store.SaveSkillsFactorySkill(Skill("bad\x1fid"), {}, {}); },
                "control characters are refused in IDs");
  ExpectFailure([&] { store.SaveSkillsFactorySkill(Skill("x"), {Program("y", 1, "")}, {}); },
                "a version must belong to its skill");
}

void TestFormat1Migration(const fs::path& root) {
  const auto path = root / "format1.sqlite";
  {
    ControllerStore store(path.string());
    store.Initialize();
    AddPlane(path);
  }
  // This process opens a store path once. A format 1 store appears only
  // before a process starts, so the test uses a copy of the SQL file at a
  // path that this process has not opened.
  const auto restarted = root / "format1-restarted.sqlite";
  for (const std::string suffix : {"", "-wal", "-shm"}) {
    if (fs::exists(path.string() + suffix)) {
      fs::copy_file(path.string() + suffix, restarted.string() + suffix);
    }
  }
  {
    // Write a format 1 store with one text skill.
    auto rocks = Rocks(restarted);
    const json old{{"version", 1},
                   {"id", "demoapp-markets"},
                   {"name", "DemoApp markets"},
                   {"group_path", "demoapp"},
                   {"description", "Market answers"},
                   {"content", "# Markets\nUse market data."},
                   {"match_terms", {"market", "рынок"}},
                   {"internal", false},
                   {"created_at", "2026-09-01"},
                   {"updated_at", "2026-10-01"},
                   {"match_patterns", {"^m"}},
                   {"tool_groups", json::array()},
                   {"allowed_tools", json::array()},
                   {"output_contract", ""},
                   {"execution_mode", ""},
                   {"routing_contract_json", "{}"}};
    Expect(rocks->Put(rocksdb::WriteOptions{}, "skill:demoapp-markets", old.dump()).ok() &&
               rocks->Put(rocksdb::WriteOptions{}, "meta:version", "1").ok() &&
               rocks->Put(rocksdb::WriteOptions{}, "meta:sqlite_cleanup", "1").ok(),
           "write format 1 store");
    Sql sql(restarted);
    Exec(sql.get(), "INSERT INTO skills_factory_skills(id) VALUES('demoapp-markets');"
                    "INSERT INTO plane_skill_bindings(plane_name,skill_id,enabled,"
                    "session_ids_json,naim_links_json,created_at,updated_at) "
                    "VALUES('plane','demoapp-markets',1,'[]','[]','c','u');");
  }
  ControllerStore store(restarted.string());
  store.Initialize();
  const auto skill = store.LoadSkillsFactorySkill("demoapp-markets");
  Expect(skill && skill->current_version == 1 && skill->name == "DemoApp markets" &&
             skill->group_path == "demoapp" && skill->blocked_reason.empty(),
         "format 1 skill becomes a skill with version 1");
  const auto version = store.LoadSkillVersion("demoapp-markets", 1);
  Expect(version && version->kind == "instructions" &&
             version->usage == "Market answers\n\n# Markets\nUse market data." &&
             version->review_status == "approved" &&
             version->review_checks == std::vector<std::string>{"migrated"} &&
             json::parse(version->author_json).at("createdIn") == "migration",
         "format 1 content becomes an approved instructions version");
  Expect(store.LoadPlaneSkillBindings("plane").size() == 1, "migration keeps bindings");
  Expect(store.LoadPlaneSkillCatalog("plane", {"demoapp-markets"})[0].current.has_value(),
         "migrated skill has a current version in the plane catalog");
  store.Initialize();
  Expect(store.LoadSkillVersions("demoapp-markets").size() == 1, "migration runs once");
}

void TestRefusedStores(const fs::path& root) {
  const auto legacy = root / "legacy.sqlite";
  {
    Sql sql(legacy);
    Exec(sql.get(), "CREATE TABLE skills_factory_skills(id TEXT PRIMARY KEY, name TEXT,"
                    " description TEXT, content TEXT, created_at TEXT, updated_at TEXT);");
  }
  ControllerStore old_sql(legacy.string());
  ExpectFailure([&] { old_sql.Initialize(); }, "skills still in SQLite are refused");

  const auto damaged = root / "damaged.sqlite";
  {
    auto rocks = Rocks(damaged);
    Expect(rocks->Put(rocksdb::WriteOptions{}, "skill:x", "{}").ok(), "write damaged store");
  }
  ControllerStore unmarked(damaged.string());
  ExpectFailure([&] { unmarked.Initialize(); }, "a store with records and no marker is refused");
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
  reader.SaveSkillsFactorySkill(Skill("once"), {}, {});
  EqualSkill(*reader.LoadSkillsFactorySkill("once"), Skill("once"));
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
    ExpectFailure([&] { store.SaveSkillsFactorySkill(Skill("recovered"), {}, {}); },
                  "injected insert failure");
    Expect(HasRocksKey(path, "meta:pending"), "failure keeps durable recovery work");
    Exec(sql.get(), "DROP TRIGGER fail_insert;");
  }
  {
    ControllerStore restarted(path.string());
    restarted.Initialize();
    EqualSkill(*restarted.LoadSkillsFactorySkill("recovered"), Skill("recovered"));
    Sql sql(path);
    Expect(sql.Count("SELECT count(*) FROM skills_factory_skills WHERE id='recovered'") == 1,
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
  const auto moved = root / "recovery-saved-rocks";
  fs::rename(RocksPath(path), moved);
  ExpectFailure([&] { restarted.LoadSkillsFactorySkills(); },
                "reads fail closed if the canonical store disappears");
  Expect(!fs::exists(RocksPath(path)), "reads do not recreate missing storage");
  fs::rename(moved, RocksPath(path));
}

void TestMemory() {
  ControllerStore first(":memory:");
  first.Initialize();
  ControllerStore second(":memory:");
  second.Initialize();
  first.SaveSkillsFactorySkill(Skill("private"), {}, {});
  Expect(!second.LoadSkillsFactorySkill("private"),
         "memory stores have separate temporary RocksDB paths");
  first.Initialize();
  EqualSkill(*first.LoadSkillsFactorySkill("private"), Skill("private"));
}

#if defined(_WIN32)
using ChildProcess = reproc::process;

ChildProcess Spawn(const std::string& executable, const std::string& mode, const fs::path& path,
                   const std::string& index) {
  const std::vector<std::string> arguments{executable, mode, path.string(), index};
  reproc::options options;
  options.redirect.parent = true;
  options.stop.first = {reproc::stop::kill, std::chrono::seconds(3)};
  ChildProcess process;
  const auto error = process.start(arguments, options);
  Expect(!error, "spawn storage process: " + error.message());
  return process;
}

void Wait(ChildProcess& process) {
  const auto [status, error] = process.wait(std::chrono::seconds(40));
  Expect(!error && status == 0, "storage child succeeds");
}
#else
using ChildProcess = pid_t;

ChildProcess Spawn(const std::string& executable, const std::string& mode, const fs::path& path,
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
#endif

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
    const auto id = "skill-" + index + "-" + std::to_string(i);
    const std::string sha(64, static_cast<char>('a' + i));
    store.SaveSkillsFactorySkill(Skill(id), {Program(id, 1, sha)}, {Package(sha, index)});
    auto approved = Program(id, 1, sha);
    approved.review_status = "approved";
    approved.review_reason = "updated by " + index;
    store.SaveSkillsFactorySkill(Skill(id, 1), {approved}, {});
    EqualVersion(*store.LoadSkillVersion(id, 1), approved);
    const auto selected = store.LoadPlaneSkillCatalog("unbound-plane", {id});
    Expect(selected.size() == 1 && !selected[0].binding && selected[0].current &&
               selected[0].current->review_reason == approved.review_reason,
           "concurrent selected catalog");
    if (i % 2 == 0) {
      Expect(store.DeleteSkillsFactorySkill(id), "concurrent delete");
      Expect(!store.LoadSkillsFactorySkill(id), "concurrent missing read");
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

void TestProcesses(const fs::path& root, const std::string& executable) {
  const auto path = root / "processes.sqlite";
  {
    ControllerStore store(path.string());
    store.Initialize();
  }
  std::vector<ChildProcess> children;
  for (int i = 0; i < 3; ++i)
    children.push_back(Spawn(executable, "--worker", path, std::to_string(i)));
  {
    std::ofstream barrier(path.string() + ".start");
  }
  for (auto& child : children) Wait(child);
  ControllerStore store(path.string());
  store.Initialize();
  Expect(store.LoadSkillsFactorySkills().size() == 18,
         "concurrent processes retain the exact record count");
  for (int process = 0; process < 3; ++process) {
    for (int i = 0; i < 12; ++i) {
      const auto id = "skill-" + std::to_string(process) + "-" + std::to_string(i);
      const auto version = store.LoadSkillVersion(id, 1);
      Expect(version.has_value() == (i % 2 != 0), "cross-process deletion is durable");
      if (version)
        Expect(version->review_reason == "updated by " + std::to_string(process),
               "cross-process update is durable");
    }
  }
  auto locker = Spawn(executable, "--lock", path, "0");
  AwaitFile(path.string() + ".locked");
  const auto start = std::chrono::steady_clock::now();
  ExpectFailure([&] { store.LoadSkillsFactorySkills(); }, "store lock has a bounded wait");
  const auto elapsed = std::chrono::steady_clock::now() - start;
  Expect(elapsed >= std::chrono::seconds(9) && elapsed < std::chrono::seconds(12),
         "lock deadline is ten seconds");
  Wait(locker);
  Expect(store.LoadSkillsFactorySkills().size() == 18, "store works after lock release");
}
}  // namespace

int main(int argc, char** argv) {
  try {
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
    TestCrud(temp.path);
    TestFormat1Migration(temp.path);
    TestRefusedStores(temp.path);
    TestRecovery(temp.path);
    TestInitializeOpensOnce(temp.path);
    TestMemory();
    TestThreads(temp.path);
    TestProcesses(temp.path, fs::canonical(argv[0]).string());
    std::cout << "canonical SkillsFactory storage tests passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "canonical SkillsFactory storage tests: " << error.what() << '\n';
    return 1;
  }
}
