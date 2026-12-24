#include "naim/state/sqlite_store.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_schema.h"
#include "naim/state/sqlite_store_support.h"

namespace {

using naim::sqlite_store_schema::kCurrentSchemaVersion;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void CloseSqlite(sqlite3* db) {
  sqlite3_close(db);
}

std::filesystem::path UniqueDbPath(const std::string& name) {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         ("naim-schema-versioning-tests-" + name + "-" + std::to_string(suffix) +
          ".sqlite");
}

// Own connection for assertions: the store keeps its own connection open and
// WAL mode lets both coexist.
std::unique_ptr<sqlite3, void (*)(sqlite3*)> OpenInspection(
    const std::filesystem::path& db_path) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.string().c_str(), &db) != SQLITE_OK) {
    const std::string message =
        db == nullptr ? "unknown sqlite open error" : sqlite3_errmsg(db);
    if (db != nullptr) {
      sqlite3_close(db);
    }
    throw std::runtime_error("failed to open test db '" + db_path.string() +
                             "': " + message);
  }
  return std::unique_ptr<sqlite3, void (*)(sqlite3*)>(db, &CloseSqlite);
}

int QuerySchemaVersion(sqlite3* db) {
  naim::SqliteStatement statement(
      db, "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;");
  if (!statement.StepRow()) {
    return -1;
  }
  return sqlite3_column_int(statement.raw(), 0);
}

std::string QueryAppliedAt(sqlite3* db) {
  naim::SqliteStatement statement(
      db, "SELECT applied_at FROM schema_migrations ORDER BY version DESC LIMIT 1;");
  if (!statement.StepRow()) {
    return "";
  }
  const auto* text = sqlite3_column_text(statement.raw(), 0);
  return text == nullptr ? "" : reinterpret_cast<const char*>(text);
}

bool TableExists(sqlite3* db, const std::string& table_name) {
  naim::SqliteStatement statement(
      db, "SELECT name FROM sqlite_master WHERE type='table' AND name=?;");
  statement.BindText(1, table_name);
  return statement.StepRow();
}

bool IndexExists(sqlite3* db, const std::string& index_name) {
  naim::SqliteStatement statement(
      db, "SELECT name FROM sqlite_master WHERE type='index' AND name=?;");
  statement.BindText(1, index_name);
  return statement.StepRow();
}

bool NodeExists(sqlite3* db, const std::string& node_name) {
  naim::SqliteStatement statement(db, "SELECT name FROM nodes WHERE name=?;");
  statement.BindText(1, node_name);
  return statement.StepRow();
}

// The controller store also owns a canonical skills store next to the db
// file; tests remove every artifact they create.
void RemoveDatabaseArtifacts(const std::filesystem::path& db_path) {
  std::error_code error;
  std::filesystem::remove(db_path, error);
  std::filesystem::remove(db_path.string() + "-wal", error);
  std::filesystem::remove(db_path.string() + "-shm", error);
  const auto skills_store =
      std::filesystem::weakly_canonical(db_path).string() + ".skills.rocksdb";
  std::filesystem::remove_all(skills_store, error);
  std::filesystem::remove(skills_store + ".lock", error);
}

void TestFreshDatabaseGetsCurrentVersion() {
  const auto db_path = UniqueDbPath("fresh");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
  }
  {
    const auto db = OpenInspection(db_path);
    Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
           "a fresh database must be stamped with the current schema version");
    Expect(!QueryAppliedAt(db.get()).empty(),
           "the migration registry must record applied_at");
    for (const auto* table : {"schema_migrations", "planes", "registered_hosts",
                              "interaction_sessions", "host_session_nonces",
                              "secured_connection_users", "file_transfer_tickets"}) {
      Expect(TableExists(db.get(), table),
             std::string("the baseline must create table ") + table);
    }
    Expect(naim::sqlite_store_support::TableHasColumn(db.get(), "registered_hosts",
                                                      "derived_role"),
           "the baseline must add registered_hosts.derived_role");
    Expect(naim::sqlite_store_support::TableHasColumn(db.get(), "planes",
                                                      "control_root"),
           "the baseline must add planes.control_root");
    Expect(naim::sqlite_store_support::TableHasColumn(db.get(), "skill_calls",
                                                      "placement"),
           "the baseline must add skill_calls.placement");
    Expect(IndexExists(db.get(), "idx_skill_calls_plane_skill"),
           "the baseline must create idx_skill_calls_plane_skill");
  }
  RemoveDatabaseArtifacts(db_path);
}

void TestRepeatedInitializeIsNoOp() {
  const auto db_path = UniqueDbPath("noop");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    {
      const auto db = OpenInspection(db_path);
      naim::sqlite_store_support::Exec(
          db.get(), "UPDATE schema_migrations SET applied_at='2000-01-01 00:00:00';");
      naim::sqlite_store_support::Exec(
          db.get(), "INSERT INTO nodes(name, platform, state) "
                    "VALUES('noop-node', 'linux', 'idle');");
      // A table the baseline would create: a rerun of the DDL would restore
      // it, a gated no-op must leave it dropped.
      naim::sqlite_store_support::Exec(db.get(), "DROP TABLE host_session_nonces;");
    }
    store.Initialize();
    {
      const auto db = OpenInspection(db_path);
      Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
             "a repeated Initialize must not change the schema version");
      Expect(QueryAppliedAt(db.get()) == "2000-01-01 00:00:00",
             "a repeated Initialize must not restamp applied_at");
      Expect(NodeExists(db.get(), "noop-node"),
             "a repeated Initialize must not touch stored data");
      Expect(!TableExists(db.get(), "host_session_nonces"),
             "a repeated Initialize must not rerun the baseline DDL");
    }
  }
  RemoveDatabaseArtifacts(db_path);
}

void TestVersionOneUpgrade() {
  const auto path = UniqueDbPath("upgrade");
  {
    naim::ControllerStore store(path.string());
    store.Initialize();
    const auto db = OpenInspection(path);
    naim::sqlite_store_support::Exec(db.get(),
        "INSERT INTO nodes(name, platform, state) VALUES('saved-node', 'linux', 'idle');"
        "DROP TABLE network_snapshots;"
        "ALTER TABLE auth_sessions DROP COLUMN ssh_key_id;"
        "UPDATE schema_migrations SET version=1;");
    store.Initialize();
    Expect(QuerySchemaVersion(db.get()) == 2 &&
               TableExists(db.get(), "network_snapshots") &&
               IndexExists(db.get(), "idx_network_snapshots_latest") &&
               naim::sqlite_store_support::TableHasColumn(db.get(), "auth_sessions", "ssh_key_id"),
           "version 2 must add network snapshots and restore the SSH session column");
    naim::sqlite_store_support::Exec(db.get(),
        "INSERT INTO network_snapshots(captured_at_ms, controller_name, payload_json) "
        "VALUES(1, 'saved-controller', '{}');");
    store.Initialize();
    naim::SqliteStatement saved(db.get(),
        "SELECT id FROM network_snapshots WHERE controller_name='saved-controller';");
    Expect(NodeExists(db.get(), "saved-node") && saved.StepRow(),
           "opening the upgraded schema twice must preserve existing and new data");
  }
  RemoveDatabaseArtifacts(path);
}

void TestLegacyDatabaseWithoutRegistryGetsStamped() {
  const auto db_path = UniqueDbPath("legacy");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    {
      const auto db = OpenInspection(db_path);
      naim::sqlite_store_support::Exec(
          db.get(), "INSERT INTO nodes(name, platform, state) "
                    "VALUES('legacy-node', 'linux', 'idle');");
      // A pre-versioning database carries the full baseline schema but no
      // registry: dropping it reproduces that state.
      naim::sqlite_store_support::Exec(db.get(), "DROP TABLE schema_migrations;");
    }
    store.Initialize();
    {
      const auto db = OpenInspection(db_path);
      Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
             "an old database without the registry must be stamped");
      Expect(!QueryAppliedAt(db.get()).empty(),
             "the stamped registry must record applied_at");
      Expect(NodeExists(db.get(), "legacy-node"),
             "the baseline reapplication must preserve stored data");
      Expect(TableExists(db.get(), "planes"),
             "the baseline reapplication must keep the tables");
      Expect(naim::sqlite_store_support::TableHasColumn(db.get(), "registered_hosts",
                                                        "derived_role"),
             "the baseline reapplication must keep the columns");
    }
  }
  RemoveDatabaseArtifacts(db_path);
}

void TestRecreatedFileGetsFullSchema() {
  const auto db_path = UniqueDbPath("recreate");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
  }
  // Remove the database file (and WAL sidecars) but keep the canonical skills
  // store: a recreated file must get the full schema again even though this
  // process already initialized this path.
  std::error_code error;
  std::filesystem::remove(db_path, error);
  std::filesystem::remove(db_path.string() + "-wal", error);
  std::filesystem::remove(db_path.string() + "-shm", error);
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
  }
  {
    const auto db = OpenInspection(db_path);
    Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
           "a recreated database must be stamped with the current version");
    Expect(TableExists(db.get(), "schema_migrations"),
           "a recreated database must get the migration registry");
    Expect(TableExists(db.get(), "planes"),
           "a recreated database must get the baseline tables");
    Expect(TableExists(db.get(), "interaction_sessions"),
           "a recreated database must get the baseline tables");
    Expect(naim::sqlite_store_support::TableHasColumn(db.get(), "planes",
                                                      "control_root"),
           "a recreated database must get the baseline columns");
    Expect(IndexExists(db.get(), "idx_skill_calls_plane_skill"),
           "a recreated database must get the baseline indexes");
  }
  RemoveDatabaseArtifacts(db_path);
}

}  // namespace

int sqlite_store_schema_tests() {
  TestFreshDatabaseGetsCurrentVersion();
  TestVersionOneUpgrade();
  TestRepeatedInitializeIsNoOp();
  TestLegacyDatabaseWithoutRegistryGetsStamped();
  TestRecreatedFileGetsFullSchema();
  return 0;
}
