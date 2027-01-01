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

void ExpectDispatchSchema(sqlite3* db) {
  for (const auto* table : {"dispatch_active_devices_v1", "dispatch_finished_v1"}) {
    Expect(TableExists(db, table), std::string("missing dispatch table ") + table);
  }
  for (const auto* index : {"dispatch_active_devices_owner_v1",
                            "dispatch_finished_expiry_v1"}) {
    Expect(IndexExists(db, index), std::string("missing dispatch index ") + index);
  }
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
    ExpectDispatchSchema(db.get());
  }
  RemoveDatabaseArtifacts(db_path);
}

void TestVersionThreeUpgrade() {
  const auto path = UniqueDbPath("dispatch-upgrade");
  {
    naim::ControllerStore store(path.string());
    store.Initialize();
    const auto db = OpenInspection(path);
    naim::sqlite_store_support::Exec(db.get(), R"SQL(
      INSERT INTO nodes(name, platform, state) VALUES('saved-node', 'linux', 'idle');
      DROP TABLE dispatch_active_devices_v1;
      DROP TABLE dispatch_finished_v1;
      UPDATE schema_migrations SET version=3 WHERE version=4;
    )SQL");
  }
  {
    naim::ControllerStore store(path.string());
    store.Initialize();
    const auto db = OpenInspection(path);
    Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
           "opening a version 3 database must record the dispatch migration");
    ExpectDispatchSchema(db.get());
    Expect(NodeExists(db.get(), "saved-node"),
           "the dispatch migration must preserve existing Controller data");
    // Simulate a version 3 database that got the tables before the migration.
    naim::sqlite_store_support::Exec(db.get(), R"SQL(
      DELETE FROM schema_migrations WHERE version=4;
      INSERT INTO dispatch_active_devices_v1
        (lease_id, owner, device, plane, generation, executor, completion_proof)
        VALUES ('active-lease', 'controller', 'device', 'plane', 333, 'worker', '');
      INSERT INTO dispatch_finished_v1
        (lease_id, plane, executor, completion_proof, expires_at)
        VALUES ('finished-lease', 'plane', 'worker', '', 100);
    )SQL");
  }
  {
    naim::ControllerStore store(path.string());
    store.Initialize();
    const auto db = OpenInspection(path);
    Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
           "the dispatch migration must also stamp a previously repaired version 3 database");
    ExpectDispatchSchema(db.get());
    naim::SqliteStatement active(
        db.get(), "SELECT 1 FROM dispatch_active_devices_v1 WHERE lease_id='active-lease';");
    naim::SqliteStatement finished(
        db.get(), "SELECT 1 FROM dispatch_finished_v1 WHERE lease_id='finished-lease';");
    Expect(active.StepRow() && finished.StepRow(),
           "the dispatch migration must preserve live and finished leases");
  }
  RemoveDatabaseArtifacts(path);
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
    Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion &&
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

void TestVersionTwoRepairsOrphans() {
  const auto path = UniqueDbPath("orphans");
  {
    naim::ControllerStore store(path.string());
    store.Initialize();
    const auto db = OpenInspection(path);
    naim::sqlite_store_support::Exec(db.get(), R"SQL(
      PRAGMA foreign_keys=OFF;
      DROP TABLE orphaned_interaction_archives;
      UPDATE schema_migrations SET version=2;
      INSERT INTO planes(name, shared_disk_name, state)
        VALUES('migration-plane', 'shared', 'running');
      INSERT INTO users(id, username, role) VALUES(1, 'kept-owner', 'user');
      INSERT INTO auth_sessions(token_hash, user_id, session_kind, expires_at) VALUES
        ('valid-token', 1, 'web', '2099-01-01'), ('orphan-token', 99, 'web', '2020-01-01');
      INSERT INTO interaction_sessions(session_id, plane_name, owner_kind, owner_user_id,
                                       archive_path, last_used_at) VALUES
        ('orphan', 'migration-plane', 'anonymous', NULL, '/private-archive', '2020-01-01'),
        ('valid', 'migration-plane', 'user', 1, '/valid-archive', '2020-01-01');
      INSERT INTO interaction_archives(session_id, plane_name, owner_kind, owner_user_id,
                                       archive_path, archive_codec, archive_sha256,
                                       archived_at, restore_state, created_at, updated_at) VALUES
        ('orphan', 'migration-plane', 'user', 99, '/private-archive', 'zstd', 'old-digest',
         '2020-01-02', 'archived', '2020-01-01', '2020-01-02'),
        ('valid', 'migration-plane', 'user', 1, '/valid-archive', 'zstd', 'valid-digest',
         '2020-01-02', 'archived', '2020-01-01', '2020-01-02');
    )SQL");

    bool upgrade_rejected = false;
    try {
      store.Initialize();
    } catch (const std::runtime_error& error) {
      upgrade_rejected = std::string(error.what()) ==
                         "an unrevoked authentication session has no user";
    }
    Expect(upgrade_rejected && QuerySchemaVersion(db.get()) == 2 &&
               !TableExists(db.get(), "orphaned_interaction_archives"),
           "an unrevoked orphan must stop the upgrade and roll back archive changes");
    naim::sqlite_store_support::Exec(db.get(),
        "UPDATE auth_sessions SET revoked_at='2020-01-02' WHERE token_hash='orphan-token';");

    store.Initialize();
    store.Initialize();
    Expect(QuerySchemaVersion(db.get()) == kCurrentSchemaVersion,
           "the version 2 database must reach the current version");
    naim::SqliteStatement check(db.get(), "PRAGMA foreign_key_check;");
    Expect(!check.StepRow(), "the upgrade must repair all the fixture's dangling references");
    naim::SqliteStatement retained(db.get(), R"SQL(
      SELECT session_id FROM orphaned_interaction_archives
      WHERE session_id='orphan' AND owner_kind='user' AND owner_user_id=99
        AND plane_name='migration-plane' AND archive_path='/private-archive'
        AND archive_codec='zstd' AND archive_sha256='old-digest'
        AND archived_at='2020-01-02' AND restore_state='archived'
        AND created_at='2020-01-01' AND updated_at='2020-01-02';
    )SQL");
    Expect(retained.StepRow(), "offline recovery must retain the original archive metadata");
    Expect(!store.LoadInteractionArchiveForOwner("migration-plane", "orphan", "anonymous",
                                                 std::nullopt) &&
               !store.LoadInteractionArchiveForOwner("migration-plane", "orphan", "user", 99),
           "the private archive must not be accessible under any live owner");
    const auto valid = store.LoadInteractionArchiveForOwner("migration-plane", "valid", "user", 1);
    Expect(valid && valid->archive_path == "/valid-archive", "the valid archive must stay usable");
    const auto eligible = store.LoadArchiveEligibleInteractionSessions("2020-01-03", 10, "", "");
    Expect(eligible.size() == 1 && eligible.front().session_id == "valid",
           "the archive sweep must not overwrite the retained file");
    const auto parent =
        store.LoadInteractionSessionForOwner("migration-plane", "orphan", "anonymous", std::nullopt);
    Expect(parent && parent->archive_path.empty(),
           "normal anonymous conversation deletion must not collect the private archive path");
    naim::SqliteStatement sessions(db.get(), "SELECT token_hash FROM auth_sessions;");
    Expect(sessions.StepRow() &&
               naim::sqlite_store_support::ToColumnText(sessions.raw(), 0) == "valid-token" &&
               !sessions.StepRow(),
           "only the revoked authentication session with no user must be removed");
  }
  {
    naim::ControllerStore reopened(path.string());
    naim::AuthSessionRecord session;
    session.token_hash = "attempt-without-user";
    session.user_id = 99;
    session.session_kind = "web";
    session.expires_at = "2099-01-01";
    bool rejected = false;
    try {
      reopened.InsertAuthSession(session);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    Expect(rejected, "a fresh connection must enforce foreign keys before Initialize");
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
  TestVersionTwoRepairsOrphans();
  TestVersionThreeUpgrade();
  TestRepeatedInitializeIsNoOp();
  TestLegacyDatabaseWithoutRegistryGetsStamped();
  TestRecreatedFileGetsFullSchema();
  return 0;
}
