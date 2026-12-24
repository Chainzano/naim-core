#include "naim/state/assignment_repository.h"

#include "naim/runtime/training_publication_control.h"
#include "naim/state/retention_repository.h"
#include "naim/state/sqlite_statement.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

namespace naim {

namespace {

using Statement = SqliteStatement;

std::string ToColumnText(sqlite3_stmt* statement, int column_index) {
  const unsigned char* text = sqlite3_column_text(statement, column_index);
  if (text == nullptr) {
    return "";
  }
  return reinterpret_cast<const char*>(text);
}

void Exec(sqlite3* db, const std::string& sql) {
  char* error_message = nullptr;
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
  if (rc != SQLITE_OK) {
    const std::string message = error_message == nullptr ? "unknown sqlite error" : error_message;
    sqlite3_free(error_message);
    throw std::runtime_error("sqlite exec failed: " + message);
  }
}

constexpr int kProxyAssignmentPruneBatchSize = 5000;
constexpr int kCacheTrimHistoryPerNode = 100;
constexpr int kCacheTrimPruneBatchSize = 500;

bool HasClaimableOrExpiredHostAssignment(sqlite3 *db,
                                         const std::string &node_name,
                                         bool control_only,
                                         bool workspace_release_allowed,
                                         const std::string &busy_plane,
                                         bool download_allowed) {
  Statement statement(
      db, "SELECT 1 FROM host_assignments "
          "WHERE node_name = ?1 AND status IN ('held', 'pending', 'claimed') "
          "AND (?3=1 OR assignment_type NOT IN "
          "('model-training-workspace-release','model-training-artifact-"
          "cleanup','model-training-cache-trim')) "
          "AND (?2=0 OR assignment_type IN "
          "('runtime-http-proxy','model-training-control') OR "
          "(?3=1 AND assignment_type IN "
          "('model-training-workspace-release','model-training-artifact-"
          "cleanup','model-training-cache-trim'))) "
          "AND (?4='' OR (assignment_type='runtime-http-proxy' "
          "AND instr(plane_name, ':' || ?4 || ':')=0)) "
          "AND (?5=1 OR assignment_type != 'model-library-download') AND ("
          "  (status = 'pending' AND attempt_count < max_attempts) "
          "  OR (status = 'pending' "
          "      AND assignment_type = 'runtime-http-proxy' "
          "      AND updated_at <= datetime('now', '-120 seconds')) "
          "  OR (status = 'claimed' "
          "      AND updated_at <= datetime('now', '-60 seconds'))"
          ") LIMIT 1;");
  statement.BindText(1, node_name);
  statement.BindInt(2, control_only ? 1 : 0);
  statement.BindInt(3, workspace_release_allowed ? 1 : 0);
  statement.BindText(4, busy_plane);
  statement.BindInt(5, download_allowed ? 1 : 0);
  return statement.StepRow();
}

}  // namespace

AssignmentRepository::AssignmentRepository(sqlite3* db) : db_(db) {}

void AssignmentRepository::ReplaceHostAssignments(
    const std::vector<HostAssignment>& assignments) {
  Exec(db_, "BEGIN IMMEDIATE TRANSACTION;");

  try {
    if (!assignments.empty()) {
      Statement supersede_statement(
          db_,
          "UPDATE host_assignments "
          "SET status = 'superseded', "
          "status_message = ?2, "
          "updated_at = CURRENT_TIMESTAMP "
          "WHERE plane_name = ?1 AND status IN ('held', 'pending', 'claimed');");
      supersede_statement.BindText(1, assignments.front().plane_name);
      supersede_statement.BindText(
          2,
          "superseded by desired generation " +
              std::to_string(assignments.front().desired_generation));
      supersede_statement.StepDone();
    }

    for (const auto& assignment : assignments) {
      InsertAssignment(assignment);
    }

    Exec(db_, "COMMIT;");
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

void AssignmentRepository::EnqueueHostAssignments(
    const std::vector<HostAssignment>& assignments,
    const std::string& supersede_reason) {
  if (assignments.empty()) {
    return;
  }

  Exec(db_, "BEGIN IMMEDIATE TRANSACTION;");

  try {
    for (const auto& assignment : assignments) {
      Statement supersede_statement(
          db_,
          "UPDATE host_assignments "
          "SET status = 'superseded', "
          "status_message = ?3, "
          "updated_at = CURRENT_TIMESTAMP "
          "WHERE plane_name = ?1 AND node_name = ?2 AND status IN ('held', 'pending', 'claimed');");
      supersede_statement.BindText(1, assignment.plane_name);
      supersede_statement.BindText(2, assignment.node_name);
      supersede_statement.BindText(
          3,
          supersede_reason.empty()
              ? "superseded by manual resync for desired generation " +
                    std::to_string(assignment.desired_generation)
              : supersede_reason);
      supersede_statement.StepDone();

      InsertAssignment(assignment);
    }

    Exec(db_, "COMMIT;");
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

int AssignmentRepository::EnsureHostAssignment(const HostAssignment& assignment) {
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    int id = 0;
    {
      Statement q(db_, "SELECT id FROM host_assignments WHERE node_name=?1 AND plane_name=?2 "
                       "AND assignment_type=?3 AND desired_generation=?4 ORDER BY id DESC LIMIT 1");
      q.BindText(1, assignment.node_name); q.BindText(2, assignment.plane_name);
      q.BindText(3, assignment.assignment_type); q.BindInt(4, assignment.desired_generation);
      if (q.StepRow()) id = sqlite3_column_int(q.raw(), 0);
    }
    if (!id) { InsertAssignment(assignment); id = static_cast<int>(sqlite3_last_insert_rowid(db_)); }
    Exec(db_, "COMMIT;");
    return id;
  } catch (...) { Exec(db_, "ROLLBACK;"); throw; }
}

int AssignmentRepository::SupersedeHostAssignmentsForPlane(
    const std::string& plane_name,
    const std::string& status_message) {
  Statement statement(
      db_,
      "UPDATE host_assignments "
      "SET status = 'superseded', status_message = ?2, updated_at = CURRENT_TIMESTAMP "
      "WHERE plane_name = ?1 AND status IN ('held', 'pending', 'claimed');");
  statement.BindText(1, plane_name);
  statement.BindText(2, status_message);
  statement.StepDone();
  return sqlite3_changes(db_);
}

std::optional<HostAssignment> AssignmentRepository::LoadHostAssignment(
    int assignment_id) const {
  Statement statement(
      db_,
      "SELECT id, node_name, plane_name, desired_generation, attempt_count, max_attempts, "
      "assignment_type, desired_state_json, artifacts_root, status, status_message, progress_json "
      "FROM host_assignments WHERE id = ?1;");
  statement.BindInt(1, assignment_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadHostAssignment(statement.raw());
}

std::optional<HostAssignment> AssignmentRepository::LoadActiveTransferAssignment(
    const std::string& node_name, int assignment_id, int* cache_seconds) const {
  // A stale claim can still be marked claimed until the next queue poll.
  Statement statement(
      db_, "SELECT id, node_name, plane_name, desired_generation, attempt_count, max_attempts, "
           "assignment_type, desired_state_json, artifacts_root, status, status_message, progress_json, "
           "CASE WHEN updated_at > datetime('now', '-58 seconds') THEN 2 ELSE 0 END "
           "FROM host_assignments WHERE id = ?2 AND node_name = ?1 AND status = 'claimed' "
           "AND updated_at > datetime('now', '-60 seconds') "
           "AND assignment_type IN ('apply-node-state', 'model-training-run', "
           "'model-training-inspect', 'model-training-workspace-release')");
  statement.BindText(1, node_name);
  statement.BindInt(2, assignment_id);
  if (!statement.StepRow()) return std::nullopt;
  // Reserve one second for SQL timestamp precision. The peer counts from RPC start.
  if (cache_seconds) *cache_seconds = sqlite3_column_int(statement.raw(), 12);
  return ReadHostAssignment(statement.raw());
}

std::vector<HostAssignment> AssignmentRepository::LoadHostAssignments(
    const std::optional<std::string>& node_name,
    const std::optional<HostAssignmentStatus>& status,
    const std::optional<std::string>& plane_name) const {
  std::vector<HostAssignment> assignments;

  const bool has_node = node_name.has_value();
  const bool has_status = status.has_value();
  const bool has_plane = plane_name.has_value();

  std::string sql =
      "SELECT id, node_name, plane_name, desired_generation, attempt_count, max_attempts, "
      "assignment_type, desired_state_json, artifacts_root, status, status_message, progress_json "
      "FROM host_assignments";
  std::vector<std::string> filters;
  int bind_index = 1;
  if (has_node || has_status || has_plane) {
    if (has_node) {
      filters.push_back("node_name = ?" + std::to_string(bind_index++));
    }
    if (has_status) {
      filters.push_back("status = ?" + std::to_string(bind_index++));
    }
    if (has_plane) {
      filters.push_back("plane_name = ?" + std::to_string(bind_index++));
    }
    sql += " WHERE ";
    for (std::size_t index = 0; index < filters.size(); ++index) {
      if (index != 0) {
        sql += " AND ";
      }
      sql += filters[index];
    }
  }
  sql += " ORDER BY id ASC;";

  Statement statement(db_, sql);
  bind_index = 1;
  if (has_node) {
    statement.BindText(bind_index++, *node_name);
  }
  if (has_status) {
    statement.BindText(bind_index++, ToString(*status));
  }
  if (has_plane) {
    statement.BindText(bind_index++, *plane_name);
  }

  while (statement.StepRow()) {
    assignments.push_back(ReadHostAssignment(statement.raw()));
  }
  return assignments;
}

std::optional<HostAssignment>
AssignmentRepository::ClaimNextHostAssignment(const std::string &node_name,
                                              bool control_only,
                                              bool workspace_release_allowed,
                                              const std::string &busy_plane,
                                              bool download_allowed) {
  if (!HasClaimableOrExpiredHostAssignment(db_, node_name, control_only,
                                           workspace_release_allowed,
                                           busy_plane, download_allowed)) {
    return std::nullopt;
  }

  Exec(db_, "BEGIN IMMEDIATE TRANSACTION;");

  try {
    {
      Statement statement(
          db_,
          "UPDATE host_assignments "
          "SET status = CASE "
          "  WHEN attempt_count >= max_attempts THEN 'failed' "
          "  ELSE 'pending' "
          "END, "
          "status_message = CASE "
          "  WHEN attempt_count >= max_attempts THEN "
          "    'claimed assignment lease expired after exhausted attempts' "
          "  ELSE "
          "    'claimed assignment lease expired; retrying' "
          "END, "
          "updated_at = CURRENT_TIMESTAMP "
          "WHERE node_name = ?1 "
          "  AND status = 'claimed' "
          "  AND updated_at <= datetime('now', '-60 seconds');");
      statement.BindText(1, node_name);
      statement.StepDone();
    }

    {
      Statement statement(
          db_,
          "UPDATE host_assignments "
          "SET status = 'failed', "
          "status_message = 'runtime HTTP proxy request expired before hostd claimed it', "
          "updated_at = CURRENT_TIMESTAMP "
          "WHERE node_name = ?1 "
          "  AND assignment_type = 'runtime-http-proxy' "
          "  AND status = 'pending' "
          "  AND updated_at <= datetime('now', '-120 seconds');");
      statement.BindText(1, node_name);
      statement.StepDone();
    }

    std::optional<HostAssignment> assignment;
    {
      Statement statement(
          db_,
          "SELECT id, node_name, plane_name, desired_generation, "
          "attempt_count, max_attempts, "
          "assignment_type, desired_state_json, artifacts_root, status, "
          "status_message, progress_json "
          "FROM host_assignments "
          "WHERE node_name = ?1 AND status = 'pending' AND attempt_count < "
          "max_attempts "
          "AND (?3=1 OR assignment_type NOT IN "
          "('model-training-workspace-release','model-training-artifact-"
          "cleanup','model-training-cache-trim')) "
          "AND (?2=0 OR assignment_type IN "
          "('runtime-http-proxy','model-training-control') OR "
          "(?3=1 AND assignment_type IN "
          "('model-training-workspace-release','model-training-artifact-"
          "cleanup','model-training-cache-trim'))) "
          "AND (?4='' OR (assignment_type='runtime-http-proxy' "
          "AND instr(plane_name, ':' || ?4 || ':')=0)) "
          "AND (?5=1 OR assignment_type != 'model-library-download') "
          "ORDER BY "
          "datetime(updated_at, CASE "
          "  WHEN assignment_type != 'runtime-http-proxy' THEN '+20 seconds' "
          "  WHEN plane_name LIKE 'runtime-http-proxy:skills:%' THEN '+0 "
          "seconds' "
          "  WHEN plane_name LIKE 'runtime-http-proxy:webgateway:%' THEN '+5 "
          "seconds' "
          "  WHEN plane_name LIKE 'runtime-http-proxy:knowledge-vault:%' THEN "
          "'+25 seconds' "
          "  ELSE '+0 seconds' "
          "END) ASC, id ASC LIMIT 1;");
      statement.BindText(1, node_name);
      statement.BindInt(2, control_only ? 1 : 0);
      statement.BindInt(3, workspace_release_allowed ? 1 : 0);
      statement.BindText(4, busy_plane);
      statement.BindInt(5, download_allowed ? 1 : 0);
      if (statement.StepRow()) {
        assignment = ReadHostAssignment(statement.raw());
      }
    }

    if (!assignment.has_value()) {
      Exec(db_, "COMMIT;");
      return std::nullopt;
    }

    if (!HasTrainingPublicationProgress(*assignment))
      assignment->progress_json =
          "{\"phase\":\"queued\",\"title\":\"Assignment claimed\",\"detail\":"
          "\"Hostd accepted the assignment and is starting work.\",\"percent\":5}";
    {
      Statement statement(
          db_,
          "UPDATE host_assignments "
          "SET status = 'claimed', status_message = '', progress_json = ?2, "
          "attempt_count = attempt_count + 1, updated_at = CURRENT_TIMESTAMP "
          "WHERE id = ?1 AND status = 'pending';");
      statement.BindInt(1, assignment->id);
      statement.BindText(2, assignment->progress_json);
      statement.StepDone();
    }

    Exec(db_, "COMMIT;");
    assignment->status = HostAssignmentStatus::Claimed;
    assignment->attempt_count += 1;
    return assignment;
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

bool AssignmentRepository::RenewHostAssignmentLease(int assignment_id) {
  Statement statement(db_, "UPDATE host_assignments SET updated_at = CURRENT_TIMESTAMP "
                           "WHERE id = ?1 AND status = 'claimed';");
  statement.BindInt(1, assignment_id);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

bool AssignmentRepository::UpdateHostAssignmentProgress(
    int assignment_id,
    const std::string& progress_json) {
  Statement statement(
      db_,
      "UPDATE host_assignments "
      "SET progress_json = CASE WHEN assignment_type='model-training-run' "
      "AND json_valid(?2) AND json_valid(progress_json) THEN CASE WHEN "
      "json_type(?2,'$.report') IS NULL AND "
      "json_type(progress_json,'$.report')='object' AND "
      "json_extract(progress_json,'$.report.assignment_id')=id AND "
      "(json_extract(progress_json,'$.report.compute_status') IN "
      "('completed','stopped') OR "
      "json_extract(progress_json,'$.report.storage_publication.status') "
      "IN ('publishing','verified','failed')) "
      "THEN json_set(?2,'$.report',json_extract(progress_json,'$.report')) "
      "ELSE ?2 END ELSE ?2 END, updated_at = CURRENT_TIMESTAMP "
      "WHERE id = ?1 AND status = 'claimed';");
  statement.BindInt(1, assignment_id);
  statement.BindText(2, progress_json.empty() ? "{}" : progress_json);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

bool AssignmentRepository::TransitionClaimedHostAssignment(
    int assignment_id,
    HostAssignmentStatus status,
    const std::string& status_message) {
  Statement statement(
      db_,
      "UPDATE host_assignments "
      "SET status = ?2, status_message = ?3, updated_at = CURRENT_TIMESTAMP "
      "WHERE id = ?1 AND status = 'claimed';");
  statement.BindInt(1, assignment_id);
  statement.BindText(2, ToString(status));
  statement.BindText(3, status_message);
  statement.StepDone();
  const bool changed = sqlite3_changes(db_) > 0;
  if (changed && assignment_id > 0 && assignment_id % 64 == 0) {
    Statement prune(
        db_,
        "DELETE FROM host_assignments WHERE id IN ("
        " SELECT id FROM host_assignments"
        " WHERE assignment_type IN ('runtime-http-proxy', 'knowledge-vault-http-proxy')"
        "   AND status IN ('applied', 'failed', 'superseded')"
        "   AND updated_at < datetime('now', '-1 day')"
        " ORDER BY id DESC LIMIT ?2 OFFSET ?1"
        ");");
    prune.BindInt64(1, RetentionRepository(db_).Load().proxy_assignments);
    prune.BindInt(2, kProxyAssignmentPruneBatchSize);
    prune.StepDone();
    // The newest row of each node has its generation and last receipt.
    Statement trims(
        db_,
        "DELETE FROM host_assignments WHERE id IN ("
        " SELECT id FROM (SELECT id,status,ROW_NUMBER() OVER ("
        "  PARTITION BY node_name ORDER BY id DESC) AS position"
        "  FROM host_assignments"
        "  WHERE assignment_type='model-training-cache-trim')"
        " WHERE position>?1 AND status IN ('applied', 'failed', 'superseded')"
        " ORDER BY id LIMIT ?2);");
    trims.BindInt(1, kCacheTrimHistoryPerNode);
    trims.BindInt(2, kCacheTrimPruneBatchSize);
    trims.StepDone();
  }
  return changed;
}

bool AssignmentRepository::CompactCompletedProxyAssignmentPayload(int assignment_id) {
  Statement statement(
      db_,
      "UPDATE host_assignments "
      "SET desired_state_json = ?2, progress_json = ?3 "
      "WHERE id = ?1 "
      "  AND assignment_type IN ('runtime-http-proxy', 'knowledge-vault-http-proxy') "
      "  AND status IN ('applied', 'failed', 'superseded');");
  statement.BindInt(1, assignment_id);
  statement.BindText(
      2,
      "{\"compacted\":true,"
      "\"reason\":\"ephemeral proxy request payload released\"}");
  statement.BindText(
      3,
      "{\"compacted\":true,"
      "\"phase\":\"completed\","
      "\"detail\":\"Ephemeral proxy response payload released after caller consumed it.\"}");
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AssignmentRepository::AbandonProxyAssignment(int assignment_id,
                                                  const std::string &reason) {
  UpdateHostAssignmentStatus(assignment_id, HostAssignmentStatus::Superseded,
                             reason);
  CompactCompletedProxyAssignmentPayload(assignment_id);
}

bool AssignmentRepository::RetryFailedHostAssignment(
    int assignment_id, const std::string &status_message,
    const std::optional<std::string> &desired_state_json) {
  Statement statement(
      db_, "UPDATE host_assignments "
           "SET status = 'pending', "
           "status_message = ?2, "
           // An explicit CPU finalization supersedes the last publication attempt.
           "progress_json = CASE WHEN assignment_type='model-training-run' "
           "AND ?3 IS NOT NULL AND json_valid(?3) THEN "
           "CASE WHEN json_type(?3,'$.result_finalization_image')='text' "
           "THEN '{}' ELSE progress_json END ELSE progress_json END, "
           "desired_state_json = COALESCE(?3, desired_state_json), "
           "max_attempts = CASE "
           "  WHEN max_attempts < attempt_count + 1 THEN attempt_count + 1 "
           "  ELSE max_attempts "
           "END, "
           "updated_at = CURRENT_TIMESTAMP "
           "WHERE id = ?1 AND status = 'failed';");
  statement.BindInt(1, assignment_id);
  statement.BindText(2, status_message);
  statement.BindOptionalText(3, desired_state_json);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AssignmentRepository::UpdateHostAssignmentStatus(
    int assignment_id,
    HostAssignmentStatus status,
    const std::string& status_message) {
  Statement statement(
      db_,
      "UPDATE host_assignments "
      "SET status = ?2, status_message = ?3, updated_at = CURRENT_TIMESTAMP "
      "WHERE id = ?1;");
  statement.BindInt(1, assignment_id);
  statement.BindText(2, ToString(status));
  statement.BindText(3, status_message);
  statement.StepDone();
}

void AssignmentRepository::InsertAssignment(const HostAssignment& assignment) {
  Statement statement(
      db_,
      "INSERT INTO host_assignments("
      "node_name, plane_name, desired_generation, attempt_count, max_attempts, "
      "assignment_type, desired_state_json, artifacts_root, status, status_message, progress_json, "
      "updated_at"
      ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, CURRENT_TIMESTAMP);");
  statement.BindText(1, assignment.node_name);
  statement.BindText(2, assignment.plane_name);
  statement.BindInt(3, assignment.desired_generation);
  statement.BindInt(4, assignment.attempt_count);
  statement.BindInt(5, assignment.max_attempts);
  statement.BindText(6, assignment.assignment_type);
  statement.BindText(7, assignment.desired_state_json);
  statement.BindText(8, assignment.artifacts_root);
  statement.BindText(9, ToString(assignment.status));
  statement.BindText(10, assignment.status_message);
  statement.BindText(11, assignment.progress_json.empty() ? "{}" : assignment.progress_json);
  statement.StepDone();
}

HostAssignment AssignmentRepository::ReadHostAssignment(sqlite3_stmt* statement) {
  HostAssignment assignment;
  assignment.id = sqlite3_column_int(statement, 0);
  assignment.node_name = ToColumnText(statement, 1);
  assignment.plane_name = ToColumnText(statement, 2);
  assignment.desired_generation = sqlite3_column_int(statement, 3);
  assignment.attempt_count = sqlite3_column_int(statement, 4);
  assignment.max_attempts = sqlite3_column_int(statement, 5);
  assignment.assignment_type = ToColumnText(statement, 6);
  assignment.desired_state_json = ToColumnText(statement, 7);
  assignment.artifacts_root = ToColumnText(statement, 8);
  assignment.status = ParseHostAssignmentStatus(ToColumnText(statement, 9));
  assignment.status_message = ToColumnText(statement, 10);
  assignment.progress_json = ToColumnText(statement, 11);
  return assignment;
}

}  // namespace naim
