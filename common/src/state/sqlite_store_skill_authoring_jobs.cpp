#include "naim/state/sqlite_store.h"

#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

namespace {

using sqlite_store_support::AsSqlite;
using sqlite_store_support::Exec;
using sqlite_store_support::ToColumnText;
using sqlite_store_support::ToOptionalColumnInt;

constexpr const char* kJobColumns =
    "id, plane_name, owner_kind, owner_user_id, session_id, task, skill_id, extends_json, "
    "status, attempts, result_json, notified, created_at, updated_at";
constexpr const char* kOpen = "status IN ('queued', 'running')";
constexpr const char* kFinished = "status IN ('approved', 'rejected', 'failed', 'cancelled')";

SkillAuthoringJobRecord ReadJob(sqlite3_stmt* statement) {
  SkillAuthoringJobRecord job;
  job.id = ToColumnText(statement, 0);
  job.plane_name = ToColumnText(statement, 1);
  job.owner_kind = ToColumnText(statement, 2);
  job.owner_user_id = ToOptionalColumnInt(statement, 3);
  job.session_id = ToColumnText(statement, 4);
  job.task = ToColumnText(statement, 5);
  job.skill_id = ToColumnText(statement, 6);
  job.extends_json = ToColumnText(statement, 7);
  job.status = ToColumnText(statement, 8);
  job.attempts = sqlite3_column_int(statement, 9);
  job.result_json = ToColumnText(statement, 10);
  job.notified = sqlite3_column_int(statement, 11) != 0;
  job.created_at = ToColumnText(statement, 12);
  job.updated_at = ToColumnText(statement, 13);
  return job;
}

std::vector<SkillAuthoringJobRecord> ReadJobs(SqliteStatement& statement) {
  std::vector<SkillAuthoringJobRecord> jobs;
  while (statement.StepRow()) jobs.push_back(ReadJob(statement.raw()));
  return jobs;
}

}  // namespace

std::string ControllerStore::InsertSkillAuthoringJob(const SkillAuthoringJobRecord& job,
                                                     int max_open_per_owner,
                                                     int max_open_per_plane) {
  // Each statement ends before COMMIT or ROLLBACK.
  const auto count = [&](bool owner) {
    SqliteStatement statement(
        AsSqlite(db_),
        std::string("SELECT COUNT(*) FROM skill_authoring_jobs WHERE plane_name = ?1 AND ") +
            kOpen + (owner ? " AND owner_kind = ?2 AND owner_user_id IS ?3" : "") + ";");
    statement.BindText(1, job.plane_name);
    if (owner) {
      statement.BindText(2, job.owner_kind);
      statement.BindOptionalInt(3, job.owner_user_id);
    }
    return statement.StepRow() ? sqlite3_column_int(statement.raw(), 0) : 0;
  };
  Exec(AsSqlite(db_), "BEGIN IMMEDIATE;");
  try {
    std::string refused;
    if (count(true) >= max_open_per_owner) {
      refused = "owner_limit";
    } else if (count(false) >= max_open_per_plane) {
      refused = "plane_limit";
    }
    if (!refused.empty()) {
      Exec(AsSqlite(db_), "ROLLBACK;");
      return refused;
    }
    {
      SqliteStatement insert(
          AsSqlite(db_),
          std::string("INSERT INTO skill_authoring_jobs(") + kJobColumns +
              ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'queued', 0, '{}', 0, "
              "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);");
      insert.BindText(1, job.id);
      insert.BindText(2, job.plane_name);
      insert.BindText(3, job.owner_kind);
      insert.BindOptionalInt(4, job.owner_user_id);
      insert.BindText(5, job.session_id);
      insert.BindText(6, job.task);
      insert.BindText(7, job.skill_id);
      insert.BindText(8, job.extends_json);
      insert.StepDone();
    }
    Exec(AsSqlite(db_), "COMMIT;");
    return {};
  } catch (...) {
    Exec(AsSqlite(db_), "ROLLBACK;");
    throw;
  }
}

std::optional<SkillAuthoringJobRecord> ControllerStore::LoadSkillAuthoringJob(
    const std::string& id) const {
  SqliteStatement statement(AsSqlite(db_), std::string("SELECT ") + kJobColumns +
                                               " FROM skill_authoring_jobs WHERE id = ?1;");
  statement.BindText(1, id);
  if (!statement.StepRow()) return std::nullopt;
  return ReadJob(statement.raw());
}

std::vector<SkillAuthoringJobRecord> ControllerStore::LoadSkillAuthoringJobs(
    const std::string& plane_name, const std::optional<std::string>& owner_kind,
    const std::optional<int>& owner_user_id, int limit) const {
  SqliteStatement statement(
      AsSqlite(db_),
      std::string("SELECT ") + kJobColumns + " FROM skill_authoring_jobs WHERE plane_name = ?1" +
          (owner_kind ? " AND owner_kind = ?2 AND owner_user_id IS ?3" : "") +
          " ORDER BY created_at DESC, rowid DESC LIMIT ?4;");
  statement.BindText(1, plane_name);
  if (owner_kind) {
    statement.BindText(2, *owner_kind);
    statement.BindOptionalInt(3, owner_user_id);
  }
  statement.BindInt(4, limit);
  return ReadJobs(statement);
}

std::optional<SkillAuthoringJobRecord> ControllerStore::ClaimQueuedSkillAuthoringJob() {
  SqliteStatement statement(
      AsSqlite(db_),
      std::string("UPDATE skill_authoring_jobs SET status = 'running', "
                  "updated_at = CURRENT_TIMESTAMP WHERE rowid = (SELECT rowid FROM "
                  "skill_authoring_jobs WHERE status = 'queued' ORDER BY created_at, rowid "
                  "LIMIT 1) AND status = 'queued' RETURNING ") +
          kJobColumns + ";");
  if (!statement.StepRow()) return std::nullopt;
  auto job = ReadJob(statement.raw());
  while (statement.StepRow()) {
  }
  return job;
}

bool ControllerStore::UpdateSkillAuthoringJob(const SkillAuthoringJobRecord& job,
                                              const std::string& expected_status) {
  SqliteStatement statement(
      AsSqlite(db_),
      "UPDATE skill_authoring_jobs SET status = ?2, attempts = ?3, result_json = ?4, "
      "updated_at = CURRENT_TIMESTAMP WHERE id = ?1 AND status = ?5;");
  statement.BindText(1, job.id);
  statement.BindText(2, job.status);
  statement.BindInt(3, job.attempts);
  statement.BindText(4, job.result_json);
  statement.BindText(5, expected_status);
  statement.StepDone();
  return sqlite3_changes(AsSqlite(db_)) == 1;
}

bool ControllerStore::TouchSkillAuthoringJob(const std::string& id) {
  SqliteStatement statement(AsSqlite(db_),
                            "UPDATE skill_authoring_jobs SET updated_at = CURRENT_TIMESTAMP "
                            "WHERE id = ?1 AND status = 'running';");
  statement.BindText(1, id);
  statement.StepDone();
  return sqlite3_changes(AsSqlite(db_)) == 1;
}

bool ControllerStore::CancelSkillAuthoringJob(const std::string& id,
                                              const std::string& result_json) {
  SqliteStatement statement(
      AsSqlite(db_), std::string("UPDATE skill_authoring_jobs SET status = 'cancelled', "
                                 "result_json = ?2, updated_at = CURRENT_TIMESTAMP WHERE id = ?1 "
                                 "AND ") +
                         kOpen + ";");
  statement.BindText(1, id);
  statement.BindText(2, result_json);
  statement.StepDone();
  return sqlite3_changes(AsSqlite(db_)) == 1;
}

int ControllerStore::FailStaleSkillAuthoringJobs(int max_age_seconds,
                                                 const std::string& result_json) {
  SqliteStatement statement(
      AsSqlite(db_),
      "UPDATE skill_authoring_jobs SET status = 'failed', result_json = ?1, "
      "updated_at = CURRENT_TIMESTAMP WHERE status = 'running' AND "
      "updated_at < datetime('now', '-' || ?2 || ' seconds');");
  statement.BindText(1, result_json);
  statement.BindInt(2, max_age_seconds);
  statement.StepDone();
  return sqlite3_changes(AsSqlite(db_));
}

std::vector<SkillAuthoringJobRecord> ControllerStore::LoadSkillAuthoringNotices(
    const std::string& plane_name, const std::string& owner_kind,
    const std::optional<int>& owner_user_id, const std::string& session_id) const {
  SqliteStatement statement(
      AsSqlite(db_),
      std::string("SELECT ") + kJobColumns +
          " FROM skill_authoring_jobs WHERE plane_name = ?1 AND owner_kind = ?2 AND "
          "owner_user_id IS ?3 AND session_id = ?4 AND notified = 0 AND " +
          kFinished + " ORDER BY updated_at, rowid LIMIT 20;");
  statement.BindText(1, plane_name);
  statement.BindText(2, owner_kind);
  statement.BindOptionalInt(3, owner_user_id);
  statement.BindText(4, session_id);
  return ReadJobs(statement);
}

void ControllerStore::MarkSkillAuthoringJobsNotified(const std::vector<std::string>& ids) {
  for (const auto& id : ids) {
    SqliteStatement statement(AsSqlite(db_),
                              "UPDATE skill_authoring_jobs SET notified = 1 WHERE id = ?1;");
    statement.BindText(1, id);
    statement.StepDone();
  }
}

}  // namespace naim
