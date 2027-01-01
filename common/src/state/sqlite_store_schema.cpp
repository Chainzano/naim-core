#include "naim/state/sqlite_store_schema.h"

#include <stdexcept>
#include <string>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include "naim/state/store_transaction.h"

namespace naim::sqlite_store_schema {

namespace {

using Statement = SqliteStatement;
using sqlite_store_support::EnsureColumn;
using sqlite_store_support::Exec;

// Browser sign-in uses passkeys only, and several administrators are allowed.
void EnsurePasskeyOnlyUserSchema(sqlite3* db) {
  EnsureColumn(db, "users", "disabled", "disabled INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(db, "registration_invites", "target_user_id",
               "target_user_id INTEGER NOT NULL DEFAULT 0");
  // A browser session that a login link opened keeps the id of the link.
  EnsureColumn(db, "auth_sessions", "login_link_id",
               "login_link_id INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(db, "auth_sessions", "ssh_key_id",
               "ssh_key_id INTEGER NOT NULL DEFAULT 0");
}

// Version 1 is today's DDL verbatim: the bootstrap tables plus every later
// additive column, index, and table. Applying it to an already current
// database never changes the resulting schema.
void ApplyBaselineSchema(sqlite3* db, std::string_view bootstrap_sql) {
  Exec(db, std::string(bootstrap_sql));
  sqlite_store_support::EnsureAccessKeySchema(db);
  EnsureColumn(db, "plane_skill_bindings", "allowed_effects_json",
               "allowed_effects_json TEXT NOT NULL DEFAULT '[\"read\"]'");
  EnsureColumn(db, "skill_calls", "placement", "placement TEXT NOT NULL DEFAULT 'plane'");
  EnsureColumn(db, "skill_calls", "client_journal_json",
               "client_journal_json TEXT NOT NULL DEFAULT '[]'");
  EnsureColumn(db, "skill_calls", "revision", "revision INTEGER NOT NULL DEFAULT 0");
  // The run log of one skill of a plane (office reflection).
  Exec(db,
       "CREATE INDEX IF NOT EXISTS idx_skill_calls_plane_skill "
       "ON skill_calls(plane_name, skill_id, created_at);");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "job_kind",
      "job_kind TEXT NOT NULL DEFAULT 'download'");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "phase",
      "phase TEXT NOT NULL DEFAULT 'queued'");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "detected_source_format",
      "detected_source_format TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "desired_output_format",
      "desired_output_format TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "quantizations_json",
      "quantizations_json TEXT NOT NULL DEFAULT '[]'");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "retained_output_paths_json",
      "retained_output_paths_json TEXT NOT NULL DEFAULT '[]'");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "staging_directory",
      "staging_directory TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "keep_base_gguf",
      "keep_base_gguf INTEGER NOT NULL DEFAULT 1");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "node_name",
      "node_name TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "model_training_jobs", "phase", "phase TEXT NOT NULL DEFAULT 'queued'");
  EnsureColumn(
      db,
      "model_training_jobs",
      "runner_profile",
      "runner_profile TEXT NOT NULL DEFAULT 'hf-trl-sft'");
  EnsureColumn(
      db,
      "model_training_jobs",
      "training_config_json",
      "training_config_json TEXT NOT NULL DEFAULT '{}'");
  EnsureColumn(
      db,
      "model_training_jobs",
      "progress_store_path",
      "progress_store_path TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "model_training_jobs",
      "adapter_artifact_path",
      "adapter_artifact_path TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "planes", "control_root", "control_root TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "planes", "artifacts_root", "artifacts_root TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "planes", "storage_namespace", "storage_namespace TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "planes", "plane_mode", "plane_mode TEXT NOT NULL DEFAULT 'compute'");
  EnsureColumn(
      db,
      "planes",
      "bootstrap_model_json",
      "bootstrap_model_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "planes",
      "interaction_settings_json",
      "interaction_settings_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "planes",
      "desired_state_json",
      "desired_state_json TEXT NOT NULL DEFAULT ''");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS host_session_nonces("
      "node_name TEXT NOT NULL,"
      "nonce TEXT NOT NULL,"
      "expires_at TEXT NOT NULL,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "PRIMARY KEY(node_name, nonce)"
      ");");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_host_session_nonces_expiry "
      "ON host_session_nonces(expires_at);");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS skills_factory_groups("
      "path TEXT PRIMARY KEY,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS secured_connection_users("
      "id TEXT PRIMARY KEY,"
      "name TEXT NOT NULL UNIQUE,"
      "public_key TEXT NOT NULL,"
      "fingerprint TEXT NOT NULL UNIQUE,"
      "search_text TEXT NOT NULL DEFAULT '',"
      "last_authorized_at TEXT NOT NULL DEFAULT '',"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "revoked_at TEXT NOT NULL DEFAULT ''"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS secured_connection_sessions("
      "token_hash TEXT PRIMARY KEY,"
      "user_id TEXT NOT NULL,"
      "plane_name TEXT NOT NULL,"
      "expires_at TEXT NOT NULL,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "revoked_at TEXT NOT NULL DEFAULT '',"
      "last_used_at TEXT NOT NULL DEFAULT '',"
      "FOREIGN KEY (user_id) REFERENCES secured_connection_users(id) ON DELETE CASCADE"
      ");");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_secured_connection_sessions_plane "
      "ON secured_connection_sessions(plane_name, user_id);");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS secured_connection_auth_log("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "plane_name TEXT NOT NULL DEFAULT '',"
      "user_id TEXT NOT NULL DEFAULT '',"
      "user_name TEXT NOT NULL DEFAULT '',"
      "fingerprint TEXT NOT NULL DEFAULT '',"
      "event_type TEXT NOT NULL,"
      "outcome TEXT NOT NULL,"
      "remote_addr TEXT NOT NULL DEFAULT '',"
      "message TEXT NOT NULL DEFAULT '',"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "payload_json TEXT NOT NULL DEFAULT '{}'"
      ");");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_secured_connection_auth_log_plane_created "
      "ON secured_connection_auth_log(plane_name, created_at DESC);");
  EnsureColumn(
      db,
      "planes",
      "inference_config_json",
      "inference_config_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "planes",
      "gateway_config_json",
      "gateway_config_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "planes",
      "runtime_gpu_nodes_json",
      "runtime_gpu_nodes_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "planes",
      "applied_generation",
      "applied_generation INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "planes",
      "rebalance_iteration",
      "rebalance_iteration INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "host_assignments",
      "progress_json",
      "progress_json TEXT NOT NULL DEFAULT '{}'");
  EnsureColumn(
      db,
      "host_observations",
      "runtime_status_json",
      "runtime_status_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "node_gpus", "memory_mb", "memory_mb INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(db, "instances", "share_mode", "share_mode TEXT NOT NULL DEFAULT 'exclusive'");
  EnsureColumn(db, "instances", "placement_mode", "placement_mode TEXT NOT NULL DEFAULT 'manual'");
  EnsureColumn(db, "instances", "priority", "priority INTEGER NOT NULL DEFAULT 100");
  EnsureColumn(db, "instances", "preemptible", "preemptible INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(db, "instances", "memory_cap_mb", "memory_cap_mb INTEGER");
  EnsureColumn(db, "instances", "memory_limit_mb", "memory_limit_mb INTEGER");
  EnsureColumn(db, "instances", "memory_swap_limit_mb", "memory_swap_limit_mb INTEGER");
  EnsureColumn(
      db,
      "host_observations",
      "instance_runtime_json",
      "instance_runtime_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "host_observations",
      "gpu_telemetry_json",
      "gpu_telemetry_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "host_observations",
      "disk_telemetry_json",
      "disk_telemetry_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "host_observations",
      "network_telemetry_json",
      "network_telemetry_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "host_observations",
      "cpu_telemetry_json",
      "cpu_telemetry_json TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "rollout_actions",
      "plane_name",
      "plane_name TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "nodes",
      "execution_mode",
      "execution_mode TEXT NOT NULL DEFAULT 'mixed'");
  EnsureColumn(
      db,
      "scheduler_worker_runtime",
      "last_scheduler_phase",
      "last_scheduler_phase TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "scheduler_worker_runtime",
      "last_status_message",
      "last_status_message TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "scheduler_plane_runtime",
      "status_message",
      "status_message TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "advertised_address",
      "advertised_address TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "public_key_base64",
      "public_key_base64 TEXT NOT NULL DEFAULT ''");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS host_peer_links("
      "observer_node_name TEXT NOT NULL,"
      "peer_node_name TEXT NOT NULL,"
      "peer_endpoint TEXT NOT NULL DEFAULT '',"
      "local_interface TEXT NOT NULL DEFAULT '',"
      "remote_address TEXT NOT NULL DEFAULT '',"
      "seen_udp INTEGER NOT NULL DEFAULT 0,"
      "tcp_reachable INTEGER NOT NULL DEFAULT 0,"
      "rtt_ms INTEGER NOT NULL DEFAULT 0,"
      "last_seen_at TEXT NOT NULL DEFAULT '',"
      "last_probe_at TEXT NOT NULL DEFAULT '',"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "PRIMARY KEY(observer_node_name, peer_node_name)"
      ");");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_host_peer_links_peer "
      "ON host_peer_links(peer_node_name, observer_node_name);");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS file_transfer_tickets("
      "ticket_id TEXT PRIMARY KEY,"
      "source_node_name TEXT NOT NULL,"
      "requester_node_name TEXT NOT NULL,"
      "source_paths_json TEXT NOT NULL DEFAULT '[]',"
      "expires_at TEXT NOT NULL,"
      "max_chunk_bytes INTEGER NOT NULL DEFAULT 0,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "last_validated_at TEXT NOT NULL DEFAULT ''"
      ");");
  EnsureColumn(db, "file_transfer_tickets", "requester_controller_fingerprint",
               "requester_controller_fingerprint TEXT NOT NULL DEFAULT ''");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS file_upload_tickets("
      "ticket_id TEXT PRIMARY KEY,"
      "target_node_name TEXT NOT NULL,"
      "uploader_node_name TEXT NOT NULL,"
      "target_relative_path TEXT NOT NULL,"
      "sha256 TEXT NOT NULL DEFAULT '',"
      "size_bytes INTEGER NOT NULL DEFAULT 0,"
      "if_missing INTEGER NOT NULL DEFAULT 1,"
      "expires_at TEXT NOT NULL,"
      "max_chunk_bytes INTEGER NOT NULL DEFAULT 0,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "last_validated_at TEXT NOT NULL DEFAULT ''"
      ");");
  EnsureColumn(db, "file_upload_tickets", "purpose",
               "purpose TEXT NOT NULL DEFAULT 'file'");
  Exec(db,
       "CREATE INDEX IF NOT EXISTS idx_file_transfer_tickets_expiry "
       "ON file_transfer_tickets(expires_at);");
  Exec(db,
       "CREATE INDEX IF NOT EXISTS idx_file_upload_tickets_expiry "
       "ON file_upload_tickets(expires_at);");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS interaction_sessions("
      "session_id TEXT PRIMARY KEY,"
      "plane_name TEXT NOT NULL,"
      "owner_kind TEXT NOT NULL DEFAULT 'anonymous',"
      "owner_user_id INTEGER,"
      "auth_session_kind TEXT NOT NULL DEFAULT '',"
      "state TEXT NOT NULL DEFAULT 'active',"
      "last_used_at TEXT NOT NULL DEFAULT '',"
      "archived_at TEXT NOT NULL DEFAULT '',"
      "archive_path TEXT NOT NULL DEFAULT '',"
      "archive_codec TEXT NOT NULL DEFAULT '',"
      "archive_sha256 TEXT NOT NULL DEFAULT '',"
      "context_state_json TEXT NOT NULL DEFAULT '{}',"
      "latest_prompt_tokens INTEGER NOT NULL DEFAULT 0,"
      "estimated_context_tokens INTEGER NOT NULL DEFAULT 0,"
      "compression_state TEXT NOT NULL DEFAULT 'none',"
      "version INTEGER NOT NULL DEFAULT 1,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "FOREIGN KEY (plane_name) REFERENCES planes(name) ON DELETE CASCADE,"
      "FOREIGN KEY (owner_user_id) REFERENCES users(id) ON DELETE CASCADE"
      ");");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_interaction_sessions_owner "
      "ON interaction_sessions(plane_name, owner_kind, owner_user_id, updated_at DESC);");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS interaction_subject_bindings("
      "plane_name TEXT NOT NULL,"
      "service_account_id TEXT NOT NULL,"
      "subject_hash TEXT NOT NULL,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "PRIMARY KEY (plane_name, service_account_id, subject_hash),"
      "FOREIGN KEY (plane_name) REFERENCES planes(name) ON DELETE CASCADE"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS interaction_messages("
      "session_id TEXT NOT NULL,"
      "seq INTEGER NOT NULL,"
      "role TEXT NOT NULL,"
      "kind TEXT NOT NULL,"
      "content_json TEXT NOT NULL DEFAULT 'null',"
      "usage_json TEXT NOT NULL DEFAULT '{}',"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "PRIMARY KEY (session_id, seq),"
      "FOREIGN KEY (session_id) REFERENCES interaction_sessions(session_id) ON DELETE CASCADE"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS interaction_summaries("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "session_id TEXT NOT NULL,"
      "turn_range_start INTEGER NOT NULL DEFAULT 0,"
      "turn_range_end INTEGER NOT NULL DEFAULT 0,"
      "summary_json TEXT NOT NULL DEFAULT '{}',"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "FOREIGN KEY (session_id) REFERENCES interaction_sessions(session_id) ON DELETE CASCADE"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS interaction_archives("
      "session_id TEXT PRIMARY KEY,"
      "plane_name TEXT NOT NULL,"
      "owner_kind TEXT NOT NULL DEFAULT 'anonymous',"
      "owner_user_id INTEGER,"
      "archive_path TEXT NOT NULL DEFAULT '',"
      "archive_codec TEXT NOT NULL DEFAULT '',"
      "archive_sha256 TEXT NOT NULL DEFAULT '',"
      "archived_at TEXT NOT NULL DEFAULT '',"
      "restore_state TEXT NOT NULL DEFAULT 'archived',"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "FOREIGN KEY (session_id) REFERENCES interaction_sessions(session_id) ON DELETE CASCADE,"
      "FOREIGN KEY (plane_name) REFERENCES planes(name) ON DELETE CASCADE,"
      "FOREIGN KEY (owner_user_id) REFERENCES users(id) ON DELETE CASCADE"
      ");");
  EnsureColumn(
      db,
      "interaction_sessions",
      "owner_kind",
      "owner_kind TEXT NOT NULL DEFAULT 'anonymous'");
  EnsureColumn(
      db,
      "interaction_sessions",
      "owner_user_id",
      "owner_user_id INTEGER");
  EnsureColumn(
      db,
      "interaction_sessions",
      "auth_session_kind",
      "auth_session_kind TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "interaction_sessions", "state", "state TEXT NOT NULL DEFAULT 'active'");
  EnsureColumn(
      db,
      "interaction_sessions",
      "last_used_at",
      "last_used_at TEXT NOT NULL DEFAULT ''");
  Exec(db, "CREATE INDEX IF NOT EXISTS idx_interaction_sessions_archive_sweep "
           "ON interaction_sessions(last_used_at, session_id) WHERE state = 'active';");
  EnsureColumn(
      db,
      "interaction_sessions",
      "archived_at",
      "archived_at TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "interaction_sessions",
      "archive_path",
      "archive_path TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "interaction_sessions",
      "archive_codec",
      "archive_codec TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "interaction_sessions",
      "archive_sha256",
      "archive_sha256 TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "interaction_sessions",
      "context_state_json",
      "context_state_json TEXT NOT NULL DEFAULT '{}'");
  EnsureColumn(
      db,
      "interaction_sessions",
      "latest_prompt_tokens",
      "latest_prompt_tokens INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "interaction_sessions",
      "estimated_context_tokens",
      "estimated_context_tokens INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "interaction_sessions",
      "compression_state",
      "compression_state TEXT NOT NULL DEFAULT 'none'");
  EnsureColumn(
      db,
      "interaction_sessions",
      "version",
      "version INTEGER NOT NULL DEFAULT 1");
  EnsureColumn(
      db,
      "registered_hosts",
      "controller_public_key_fingerprint",
      "controller_public_key_fingerprint TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "transport_mode",
      "transport_mode TEXT NOT NULL DEFAULT 'out'");
  EnsureColumn(
      db,
      "registered_hosts",
      "execution_mode",
      "execution_mode TEXT NOT NULL DEFAULT 'mixed'");
  EnsureColumn(
      db,
      "registered_hosts",
      "registration_state",
      "registration_state TEXT NOT NULL DEFAULT 'registered'");
  EnsureColumn(
      db,
      "registered_hosts",
      "onboarding_key_hash",
      "onboarding_key_hash TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "onboarding_state",
      "onboarding_state TEXT NOT NULL DEFAULT 'none'");
  EnsureColumn(
      db,
      "registered_hosts",
      "derived_role",
      "derived_role TEXT NOT NULL DEFAULT 'ineligible'");
  EnsureColumn(
      db,
      "registered_hosts",
      "role_reason",
      "role_reason TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "storage_role_enabled",
      "storage_role_enabled INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "registered_hosts",
      "last_inventory_scan_at",
      "last_inventory_scan_at TEXT NOT NULL DEFAULT ''");
  EnsureColumn(db, "registered_hosts", "pool", "pool TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "session_state",
      "session_state TEXT NOT NULL DEFAULT 'disconnected'");
  EnsureColumn(
      db,
      "registered_hosts",
      "session_token",
      "session_token TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "session_expires_at",
      "session_expires_at TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "session_host_sequence",
      "session_host_sequence INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "registered_hosts",
      "session_controller_sequence",
      "session_controller_sequence INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "registered_hosts",
      "capabilities_json",
      "capabilities_json TEXT NOT NULL DEFAULT '{}'");
  EnsureColumn(
      db,
      "registered_hosts",
      "status_message",
      "status_message TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "last_session_at",
      "last_session_at TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "registered_hosts",
      "last_heartbeat_at",
      "last_heartbeat_at TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "node_name",
      "node_name TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "hidden",
      "hidden INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(
      db,
      "model_library_download_jobs",
      "transport",
      "transport TEXT NOT NULL DEFAULT 'xet'");
  EnsureColumn(
      db,
      "knowledge_vault_services",
      "lineage_id",
      "lineage_id TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "knowledge_vault_services",
      "head_event_hash",
      "head_event_hash TEXT NOT NULL DEFAULT ''");
  EnsureColumn(
      db,
      "knowledge_vault_services",
      "placement_generation",
      "placement_generation INTEGER NOT NULL DEFAULT 0");
  EnsurePasskeyOnlyUserSchema(db);
}

// A version 1 database can predate network snapshots or the SSH session column.
void ApplyVersionTwo(sqlite3* db) {
  EnsureColumn(db, "auth_sessions", "ssh_key_id",
               "ssh_key_id INTEGER NOT NULL DEFAULT 0");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS network_snapshots("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "captured_at_ms INTEGER NOT NULL,"
      "controller_name TEXT NOT NULL,"
      "payload_json TEXT NOT NULL,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
      ");");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_network_snapshots_latest "
      "ON network_snapshots(captured_at_ms DESC, id DESC);");
}

// Keep legacy private archives with missing users for offline recovery.
void ApplyVersionThree(sqlite3* db) {
  Exec(db, R"SQL(
    CREATE TABLE IF NOT EXISTS orphaned_interaction_archives (
      session_id TEXT PRIMARY KEY NOT NULL,
      plane_name TEXT NOT NULL,
      owner_kind TEXT NOT NULL,
      owner_user_id INTEGER NOT NULL,
      archive_path TEXT NOT NULL,
      archive_codec TEXT NOT NULL,
      archive_sha256 TEXT NOT NULL,
      archived_at TEXT NOT NULL,
      restore_state TEXT NOT NULL,
      created_at TEXT NOT NULL,
      updated_at TEXT NOT NULL
    );
    INSERT INTO orphaned_interaction_archives (
      session_id, plane_name, owner_kind, owner_user_id, archive_path,
      archive_codec, archive_sha256, archived_at, restore_state, created_at, updated_at
    )
    SELECT session_id, plane_name, owner_kind, owner_user_id, archive_path,
           archive_codec, archive_sha256, archived_at, restore_state, created_at, updated_at
    FROM interaction_archives AS archive
    WHERE archive.owner_user_id IS NOT NULL AND NOT EXISTS (
      SELECT 1 FROM users WHERE id = archive.owner_user_id
    );

    -- Keep normal conversation deletion away from the retained archive file.
    UPDATE interaction_sessions AS session
    SET archive_path = '', archive_codec = '', archive_sha256 = ''
    WHERE session.archive_path != '' AND EXISTS (
      SELECT 1 FROM orphaned_interaction_archives AS archive
      WHERE archive.session_id = session.session_id
        AND archive.plane_name = session.plane_name
        AND archive.archive_path = session.archive_path
    );
    DELETE FROM interaction_archives AS archive
    WHERE archive.owner_user_id IS NOT NULL AND NOT EXISTS (
      SELECT 1 FROM users WHERE id = archive.owner_user_id
    );
    DELETE FROM auth_sessions AS session
    WHERE session.revoked_at != '' AND NOT EXISTS (
      SELECT 1 FROM users WHERE id = session.user_id
    );
  )SQL");
  Statement unresolved(db,
      "SELECT 1 FROM auth_sessions AS session WHERE NOT EXISTS "
      "(SELECT 1 FROM users WHERE id = session.user_id) LIMIT 1;");
  if (unresolved.StepRow()) {
    throw std::runtime_error("an unrevoked authentication session has no user");
  }
}

void ApplyVersionFour(sqlite3* db) {
  Exec(db, R"SQL(
    CREATE TABLE IF NOT EXISTS dispatch_active_devices_v1 (
        lease_id TEXT NOT NULL,
        owner TEXT NOT NULL,
        device TEXT NOT NULL,
        plane TEXT NOT NULL,
        generation INTEGER NOT NULL,
        executor TEXT NOT NULL,
        completion_proof TEXT NOT NULL,
        uncertain INTEGER NOT NULL DEFAULT 0,
        started_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
        PRIMARY KEY (lease_id, device)
    );
    CREATE INDEX IF NOT EXISTS dispatch_active_devices_owner_v1
        ON dispatch_active_devices_v1(owner, uncertain, device);
    CREATE TABLE IF NOT EXISTS dispatch_finished_v1 (
        lease_id TEXT NOT NULL,
        plane TEXT NOT NULL,
        executor TEXT NOT NULL,
        completion_proof TEXT NOT NULL,
        expires_at INTEGER NOT NULL,
        PRIMARY KEY (lease_id, plane, executor, completion_proof)
    );
    CREATE INDEX IF NOT EXISTS dispatch_finished_expiry_v1 ON dispatch_finished_v1(expires_at);
  )SQL");
}

// The migration registry. Every database records the highest schema version
// applied to it; databases older than versioning have no registry and read as
// version 0.
void EnsureSchemaMigrationsTable(sqlite3* db) {
  Exec(db,
       "CREATE TABLE IF NOT EXISTS schema_migrations("
       "version INTEGER PRIMARY KEY,"
       "applied_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP"
       ");");
}

// The bootstrap SQL carries the per-connection pragmas. InitializeSchema must
// apply them on every call, not only on the baseline path: foreign_keys is
// per connection, and ReplaceDesiredState relies on its cascade deletes.
void EnsureConnectionPragmas(sqlite3* db) {
  Exec(db, "PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;");
}

int LoadSchemaVersion(sqlite3* db) {
  Statement statement(db, "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;");
  if (!statement.StepRow()) {
    return 0;
  }
  return sqlite3_column_int(statement.raw(), 0);
}

void StampSchemaVersion(sqlite3* db, int version) {
  Statement statement(db, "INSERT OR REPLACE INTO schema_migrations(version) VALUES (?);");
  statement.BindInt(1, version);
  statement.StepDone();
}

}  // namespace

void InitializeSchema(sqlite3* db, std::string_view bootstrap_sql) {
  EnsureConnectionPragmas(db);
  EnsureSchemaMigrationsTable(db);
  const int version = LoadSchemaVersion(db);
  if (version >= kCurrentSchemaVersion) {
    // Steady state: one registry read instead of the full DDL run. Callers
    // hold the canonical store lock, so concurrent initializations cannot
    // race through this gate.
    return;
  }
  if (version < 1) {
    ApplyBaselineSchema(db, bootstrap_sql);
  }
  StoreTransaction transaction(db);
  if (version < 2) {
    ApplyVersionTwo(db);
  }
  if (version < 3) {
    ApplyVersionThree(db);
  }
  if (version < 4) {
    ApplyVersionFour(db);
  }
  StampSchemaVersion(db, kCurrentSchemaVersion);
  transaction.Commit();
}

}  // namespace naim::sqlite_store_schema
