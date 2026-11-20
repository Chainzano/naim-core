#include "naim/state/sqlite_store_schema.h"

#include <string>
#include <vector>

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include "naim/state/state_json.h"

namespace naim::sqlite_store_schema {

namespace {

using Statement = SqliteStatement;
using sqlite_store_support::EnsureColumn;
using sqlite_store_support::Exec;
using sqlite_store_support::ToColumnText;

void BackfillDesiredStateJson(sqlite3* db, const LoadDesiredStateFn& load_desired_state) {
  Statement plane_statement(
      db,
      "SELECT name FROM planes WHERE desired_state_json = '' ORDER BY name ASC;");
  std::vector<std::string> plane_names;
  while (plane_statement.StepRow()) {
    plane_names.push_back(ToColumnText(plane_statement.raw(), 0));
  }
  for (const auto& plane_name : plane_names) {
    const auto desired_state = load_desired_state(plane_name);
    if (!desired_state.has_value()) {
      continue;
    }
    Statement update_statement(
        db,
        "UPDATE planes SET desired_state_json = ?2 WHERE name = ?1;");
    update_statement.BindText(1, plane_name);
    update_statement.BindText(2, SerializeDesiredStateV2Json(*desired_state));
    update_statement.StepDone();
  }
  Statement clear_legacy_statement(
      db,
      "UPDATE planes SET interaction_settings_json = '' WHERE interaction_settings_json != '';");
  clear_legacy_statement.StepDone();
}

void BackfillRolloutActionPlaneName(sqlite3* db) {
  Statement blank_rollout_statement(
      db,
      "SELECT 1 FROM rollout_actions WHERE plane_name = '' LIMIT 1;");
  if (!blank_rollout_statement.StepRow()) {
    return;
  }
  Statement plane_statement(
      db,
      "SELECT name FROM planes ORDER BY generation DESC, created_at DESC LIMIT 1;");
  if (!plane_statement.StepRow()) {
    return;
  }
  const std::string plane_name = ToColumnText(plane_statement.raw(), 0);
  if (plane_name.empty()) {
    return;
  }
  Statement backfill_statement(
      db,
      "UPDATE rollout_actions SET plane_name = ?1 WHERE plane_name = '';");
  backfill_statement.BindText(1, plane_name);
  backfill_statement.StepDone();
}

bool TableHasColumn(sqlite3* db, const std::string& table, const std::string& column) {
  Statement statement(db, "PRAGMA table_info(" + table + ");");
  while (statement.StepRow()) {
    const auto* value = sqlite3_column_text(statement.raw(), 1);
    const std::string name =
        value == nullptr ? std::string{} : reinterpret_cast<const char*>(value);
    if (name == column) {
      return true;
    }
  }
  return false;
}

void EnsureMaglevMeshPrincipalSchema(sqlite3* db) {
  if (TableHasColumn(db, "maglev_devices", "principal_key") &&
      TableHasColumn(db, "maglev_active_surfaces", "principal_key") &&
      TableHasColumn(db, "maglev_relay_messages", "principal_key")) {
    if (!TableHasColumn(db, "maglev_devices", "signature_algorithm")) {
      Exec(db, "ALTER TABLE maglev_devices ADD COLUMN signature_algorithm TEXT NOT NULL DEFAULT '';");
    }
    if (!TableHasColumn(db, "maglev_devices", "device_address")) {
      Exec(db, "ALTER TABLE maglev_devices ADD COLUMN device_address TEXT NOT NULL DEFAULT '';");
    }
    return;
  }

  Exec(db, "PRAGMA foreign_keys=OFF;");
  Exec(db, "BEGIN IMMEDIATE;");
  try {
    Exec(db, "ALTER TABLE maglev_devices RENAME TO maglev_devices_old;");
    Exec(db, "ALTER TABLE maglev_active_surfaces RENAME TO maglev_active_surfaces_old;");
    Exec(db, "ALTER TABLE maglev_relay_messages RENAME TO maglev_relay_messages_old;");
    Exec(
        db,
        "CREATE TABLE maglev_devices("
        "device_id TEXT PRIMARY KEY,"
        "user_id INTEGER NOT NULL DEFAULT 0,"
        "principal_key TEXT NOT NULL DEFAULT '',"
        "device_name TEXT NOT NULL,"
        "device_role TEXT NOT NULL DEFAULT 'owner',"
        "public_key TEXT NOT NULL DEFAULT '',"
        "signature_algorithm TEXT NOT NULL DEFAULT '',"
        "device_address TEXT NOT NULL DEFAULT '',"
        "scopes_json TEXT NOT NULL DEFAULT '[]',"
        "relay_url TEXT NOT NULL DEFAULT '',"
        "lan_endpoint TEXT NOT NULL DEFAULT '',"
        "transport_mode TEXT NOT NULL DEFAULT 'unknown',"
        "last_seen_at TEXT NOT NULL DEFAULT '',"
        "active INTEGER NOT NULL DEFAULT 0,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "revoked_at TEXT NOT NULL DEFAULT ''"
        ");");
    Exec(
        db,
        "INSERT INTO maglev_devices("
        "device_id,user_id,principal_key,device_name,device_role,public_key,signature_algorithm,device_address,scopes_json,"
        "relay_url,lan_endpoint,transport_mode,last_seen_at,active,created_at,updated_at,revoked_at"
        ") SELECT device_id,user_id,'user:' || user_id,device_name,device_role,public_key,'','',scopes_json,"
        "relay_url,lan_endpoint,transport_mode,last_seen_at,active,created_at,updated_at,revoked_at "
        "FROM maglev_devices_old;");
    Exec(
        db,
        "CREATE TABLE maglev_active_surfaces("
        "principal_key TEXT PRIMARY KEY,"
        "user_id INTEGER NOT NULL DEFAULT 0,"
        "device_id TEXT NOT NULL,"
        "lease_expires_at TEXT NOT NULL DEFAULT '',"
        "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "FOREIGN KEY (device_id) REFERENCES maglev_devices(device_id) ON DELETE CASCADE"
        ");");
    Exec(
        db,
        "INSERT INTO maglev_active_surfaces(principal_key,user_id,device_id,lease_expires_at,updated_at) "
        "SELECT 'user:' || user_id,user_id,device_id,lease_expires_at,updated_at "
        "FROM maglev_active_surfaces_old;");
    Exec(
        db,
        "CREATE TABLE maglev_relay_messages("
        "message_id TEXT PRIMARY KEY,"
        "user_id INTEGER NOT NULL DEFAULT 0,"
        "principal_key TEXT NOT NULL DEFAULT '',"
        "source_device_id TEXT NOT NULL,"
        "target_device_id TEXT NOT NULL,"
        "payload_ciphertext TEXT NOT NULL,"
        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "expires_at TEXT NOT NULL DEFAULT '',"
        "delivered_at TEXT NOT NULL DEFAULT ''"
        ");");
    Exec(
        db,
        "INSERT INTO maglev_relay_messages("
        "message_id,user_id,principal_key,source_device_id,target_device_id,payload_ciphertext,"
        "created_at,expires_at,delivered_at"
        ") SELECT message_id,user_id,'user:' || user_id,source_device_id,target_device_id,payload_ciphertext,"
        "created_at,expires_at,delivered_at FROM maglev_relay_messages_old;");
    Exec(db, "DROP TABLE maglev_relay_messages_old;");
    Exec(db, "DROP TABLE maglev_active_surfaces_old;");
    Exec(db, "DROP TABLE maglev_devices_old;");
    Exec(db, "COMMIT;");
  } catch (...) {
    Exec(db, "ROLLBACK;");
    Exec(db, "PRAGMA foreign_keys=ON;");
    throw;
  }
  Exec(db, "PRAGMA foreign_keys=ON;");
}

// Earlier releases kept bearer tokens in clear text. This replaces each token
// with its SHA-256 hash and renames the column, so the migration runs once and
// the current sessions and invites stay valid.
// Runs a one-time change in an immediate transaction. The condition is read
// again inside the transaction, so a second controller process that opens
// the database at the same time does not repeat the change.
template <typename Needed, typename Change>
void RunOnceInTransaction(sqlite3* db, const Needed& needed, const Change& change) {
  if (!needed()) {
    return;
  }
  Exec(db, "BEGIN IMMEDIATE;");
  try {
    if (needed()) {
      change();
    }
    Exec(db, "COMMIT;");
  } catch (...) {
    Exec(db, "ROLLBACK;");
    throw;
  }
}

bool IndexExists(sqlite3* db, const std::string& name) {
  Statement statement(
      db, "SELECT 1 FROM sqlite_master WHERE type = 'index' AND name = ?1;");
  statement.BindText(1, name);
  return statement.StepRow();
}

void HashStoredTokens(sqlite3* db, const std::string& table) {
  RunOnceInTransaction(db, [&] { return TableHasColumn(db, table, "token"); }, [&] {
    std::vector<std::string> tokens;
    {
      Statement select(db, "SELECT token FROM " + table + ";");
      while (select.StepRow()) {
        tokens.push_back(ToColumnText(select.raw(), 0));
      }
    }
    for (const auto& token : tokens) {
      Statement update(db, "UPDATE " + table + " SET token = ?2 WHERE token = ?1;");
      update.BindText(1, token);
      update.BindText(2, ComputeSha256Hex(token));
      update.StepDone();
    }
    Exec(db, "ALTER TABLE " + table + " RENAME COLUMN token TO token_hash;");
  });
}

// Browser sign-in uses passkeys only, and several administrators are allowed.
void EnsurePasskeyOnlyUserSchema(sqlite3* db) {
  RunOnceInTransaction(db, [&] { return IndexExists(db, "idx_users_single_admin"); },
                       [&] { Exec(db, "DROP INDEX idx_users_single_admin;"); });
  RunOnceInTransaction(db, [&] { return TableHasColumn(db, "users", "password_hash"); },
                       [&] { Exec(db, "ALTER TABLE users DROP COLUMN password_hash;"); });
  EnsureColumn(db, "users", "disabled", "disabled INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(db, "registration_invites", "target_user_id",
               "target_user_id INTEGER NOT NULL DEFAULT 0");
}

}  // namespace

void InitializeSchema(
    sqlite3* db,
    std::string_view bootstrap_sql,
    const LoadDesiredStateFn& load_desired_state) {
  Exec(db, std::string(bootstrap_sql));
  sqlite_store_support::EnsureAccessKeySchema(db);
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
  // After migration this table contains only the foreign-key ID index.
  if (sqlite_store_support::TableHasColumn(db, "skills_factory_skills", "content")) {
    EnsureColumn(
        db,
        "skills_factory_skills",
        "group_path",
        "group_path TEXT NOT NULL DEFAULT ''");
    EnsureColumn(
        db,
        "skills_factory_skills",
        "match_terms_json",
        "match_terms_json TEXT NOT NULL DEFAULT '[]'");
    EnsureColumn(
        db,
        "skills_factory_skills",
        "internal",
        "internal INTEGER NOT NULL DEFAULT 0");
    EnsureColumn(db, "skills_factory_skills", "match_patterns_json",
                 "match_patterns_json TEXT NOT NULL DEFAULT '[]'");
    EnsureColumn(db, "skills_factory_skills", "tool_groups_json",
                 "tool_groups_json TEXT NOT NULL DEFAULT '[]'");
    EnsureColumn(db, "skills_factory_skills", "allowed_tools_json",
                 "allowed_tools_json TEXT NOT NULL DEFAULT '[]'");
    EnsureColumn(db, "skills_factory_skills", "output_contract",
                 "output_contract TEXT NOT NULL DEFAULT ''");
    EnsureColumn(db, "skills_factory_skills", "skill_execution_mode",
                 "skill_execution_mode TEXT NOT NULL DEFAULT ''");
    EnsureColumn(db, "skills_factory_skills", "routing_contract_json",
                 "routing_contract_json TEXT NOT NULL DEFAULT '{}'");
  }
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
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS maglev_devices("
      "device_id TEXT PRIMARY KEY,"
      "user_id INTEGER NOT NULL DEFAULT 0,"
      "principal_key TEXT NOT NULL DEFAULT '',"
      "device_name TEXT NOT NULL,"
      "device_role TEXT NOT NULL DEFAULT 'owner',"
      "public_key TEXT NOT NULL DEFAULT '',"
      "signature_algorithm TEXT NOT NULL DEFAULT '',"
      "device_address TEXT NOT NULL DEFAULT '',"
      "scopes_json TEXT NOT NULL DEFAULT '[]',"
      "relay_url TEXT NOT NULL DEFAULT '',"
      "lan_endpoint TEXT NOT NULL DEFAULT '',"
      "transport_mode TEXT NOT NULL DEFAULT 'unknown',"
      "last_seen_at TEXT NOT NULL DEFAULT '',"
      "active INTEGER NOT NULL DEFAULT 0,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "revoked_at TEXT NOT NULL DEFAULT ''"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS maglev_active_surfaces("
      "principal_key TEXT PRIMARY KEY,"
      "user_id INTEGER NOT NULL DEFAULT 0,"
      "device_id TEXT NOT NULL,"
      "lease_expires_at TEXT NOT NULL DEFAULT '',"
      "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "FOREIGN KEY (device_id) REFERENCES maglev_devices(device_id) ON DELETE CASCADE"
      ");");
  Exec(
      db,
      "CREATE TABLE IF NOT EXISTS maglev_relay_messages("
      "message_id TEXT PRIMARY KEY,"
      "user_id INTEGER NOT NULL DEFAULT 0,"
      "principal_key TEXT NOT NULL DEFAULT '',"
      "source_device_id TEXT NOT NULL,"
      "target_device_id TEXT NOT NULL,"
      "payload_ciphertext TEXT NOT NULL,"
      "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
      "expires_at TEXT NOT NULL DEFAULT '',"
      "delivered_at TEXT NOT NULL DEFAULT ''"
      ");");
  EnsureMaglevMeshPrincipalSchema(db);
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_maglev_devices_user_active "
      "ON maglev_devices(user_id, active, last_seen_at DESC);");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_maglev_devices_principal_active "
      "ON maglev_devices(principal_key, active, last_seen_at DESC);");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_maglev_relay_messages_target "
      "ON maglev_relay_messages(user_id, target_device_id, delivered_at, created_at);");
  Exec(
      db,
      "CREATE INDEX IF NOT EXISTS idx_maglev_relay_messages_principal_target "
      "ON maglev_relay_messages(principal_key, target_device_id, delivered_at, created_at);");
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
  BackfillDesiredStateJson(db, load_desired_state);
  EnsureColumn(
      db,
      "rollout_actions",
      "plane_name",
      "plane_name TEXT NOT NULL DEFAULT ''");
  BackfillRolloutActionPlaneName(db);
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
  HashStoredTokens(db, "auth_sessions");
  HashStoredTokens(db, "registration_invites");
  HashStoredTokens(db, "secured_connection_sessions");
}

}  // namespace naim::sqlite_store_schema
