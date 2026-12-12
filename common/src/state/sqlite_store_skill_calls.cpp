#include "naim/state/sqlite_store.h"

#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

namespace {

using sqlite_store_support::AsSqlite;
using sqlite_store_support::ToColumnText;
using sqlite_store_support::ToOptionalColumnInt;

constexpr const char* kSkillCallColumns =
    "id, plane_name, owner_kind, owner_user_id, session_id, knowledge_json, tool_call_id, "
    "skill_id, version, package_sha256, arguments_json, journal_json, pending_json, status, "
    "result_json, duration_ms, placement, client_journal_json, revision, created_at, "
    "updated_at, expires_at";

// The time format of the other expiring rows of this store.
constexpr const char* kNow = "strftime('%Y-%m-%d %H:%M:%S', 'now')";
constexpr const char* kOpenExpiry = "strftime('%Y-%m-%d %H:%M:%S', 'now', '+24 hours')";
constexpr const char* kFinishedExpiry = "strftime('%Y-%m-%d %H:%M:%S', 'now', '+30 days')";

bool Finished(const std::string& status) { return status == "completed" || status == "failed"; }

SkillCallRecord ReadSkillCall(sqlite3_stmt* statement) {
  SkillCallRecord call;
  call.id = ToColumnText(statement, 0);
  call.plane_name = ToColumnText(statement, 1);
  call.owner_kind = ToColumnText(statement, 2);
  call.owner_user_id = ToOptionalColumnInt(statement, 3);
  call.session_id = ToColumnText(statement, 4);
  call.knowledge_json = ToColumnText(statement, 5);
  call.tool_call_id = ToColumnText(statement, 6);
  call.skill_id = ToColumnText(statement, 7);
  call.version = sqlite3_column_int(statement, 8);
  call.package_sha256 = ToColumnText(statement, 9);
  call.arguments_json = ToColumnText(statement, 10);
  call.journal_json = ToColumnText(statement, 11);
  call.pending_json = ToColumnText(statement, 12);
  call.status = ToColumnText(statement, 13);
  call.result_json = ToColumnText(statement, 14);
  call.duration_ms = sqlite3_column_int(statement, 15);
  call.placement = ToColumnText(statement, 16);
  call.client_journal_json = ToColumnText(statement, 17);
  call.revision = sqlite3_column_int(statement, 18);
  call.created_at = ToColumnText(statement, 19);
  call.updated_at = ToColumnText(statement, 20);
  call.expires_at = ToColumnText(statement, 21);
  return call;
}

}  // namespace

void ControllerStore::InsertSkillCall(const SkillCallRecord& call) {
  // Each insert removes a bounded number of expired calls, so the table
  // does not grow without limit.
  SqliteStatement expired(
      AsSqlite(db_),
      std::string("DELETE FROM skill_calls WHERE rowid IN (SELECT rowid FROM skill_calls "
                  "WHERE expires_at < ") +
          kNow + " LIMIT 1000);");
  expired.StepDone();
  SqliteStatement statement(
      AsSqlite(db_),
      std::string("INSERT INTO skill_calls(") + kSkillCallColumns +
          ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?18, "
          "?19, 0, " +
          kNow + ", " + kNow + ", COALESCE(NULLIF(?17, ''), " + kOpenExpiry + "));");
  statement.BindText(1, call.id);
  statement.BindText(2, call.plane_name);
  statement.BindText(3, call.owner_kind);
  statement.BindOptionalInt(4, call.owner_user_id);
  statement.BindText(5, call.session_id);
  statement.BindText(6, call.knowledge_json);
  statement.BindText(7, call.tool_call_id);
  statement.BindText(8, call.skill_id);
  statement.BindInt(9, call.version);
  statement.BindText(10, call.package_sha256);
  statement.BindText(11, call.arguments_json);
  statement.BindText(12, call.journal_json);
  statement.BindText(13, call.pending_json);
  statement.BindText(14, call.status);
  statement.BindText(15, call.result_json);
  statement.BindInt(16, call.duration_ms);
  statement.BindText(17, call.expires_at);
  statement.BindText(18, call.placement);
  statement.BindText(19, call.client_journal_json);
  statement.StepDone();
}

std::optional<SkillCallRecord> ControllerStore::LoadSkillCall(const std::string& id) const {
  SqliteStatement statement(AsSqlite(db_),
                            std::string("SELECT ") + kSkillCallColumns +
                                " FROM skill_calls WHERE id = ?1 AND expires_at >= " + kNow +
                                ";");
  statement.BindText(1, id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadSkillCall(statement.raw());
}

std::vector<SkillCallRecord> ControllerStore::LoadRecentSkillCalls(const std::string& plane_name,
                                                                  const std::string& skill_id,
                                                                  int limit) const {
  SqliteStatement statement(AsSqlite(db_),
                            std::string("SELECT ") + kSkillCallColumns +
                                " FROM skill_calls WHERE plane_name = ?1 AND skill_id = ?2 AND "
                                "expires_at >= " +
                                kNow + " ORDER BY created_at DESC, id DESC LIMIT ?3;");
  statement.BindText(1, plane_name);
  statement.BindText(2, skill_id);
  statement.BindInt(3, limit);
  std::vector<SkillCallRecord> calls;
  while (statement.StepRow()) {
    calls.push_back(ReadSkillCall(statement.raw()));
  }
  return calls;
}

bool ControllerStore::UpdateSkillCall(SkillCallRecord& call,
                                      const std::string& expected_status) {
  const bool finished = Finished(call.status);
  SqliteStatement statement(
      AsSqlite(db_),
      std::string("UPDATE skill_calls SET journal_json = ?2, pending_json = ?3, status = ?4, "
                  "result_json = ?5, duration_ms = ?6, placement = ?8, client_journal_json = ?9, "
                  "revision = revision + 1, updated_at = ") +
          kNow + ", expires_at = " +
          (finished ? std::string(kFinishedExpiry)
                    : std::string("CASE WHEN ?8 = 'device' THEN expires_at ELSE ") + kOpenExpiry +
                          " END") +
          " WHERE id = ?1 AND status = ?7 AND revision = ?10;");
  statement.BindText(1, call.id);
  // The journal is needed only to run the call again.
  statement.BindText(2, finished ? std::string("[]") : call.journal_json);
  statement.BindText(3, call.pending_json);
  statement.BindText(4, call.status);
  statement.BindText(5, call.result_json);
  statement.BindInt(6, call.duration_ms);
  statement.BindText(7, expected_status);
  statement.BindText(8, call.placement);
  statement.BindText(9, call.client_journal_json);
  statement.BindInt(10, call.revision);
  statement.StepDone();
  if (sqlite3_changes(AsSqlite(db_)) != 1) return false;
  ++call.revision;
  return true;
}

}  // namespace naim
