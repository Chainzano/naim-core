#include "naim/state/sqlite_store.h"

#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

namespace {

using sqlite_store_support::AsSqlite;
using sqlite_store_support::Exec;
using sqlite_store_support::ToColumnText;

constexpr const char* kSkillDataKeyColumns =
    "plane_name, owner_key, root_skill_id, key_sha256, block_id, bytes, expires_at, updated_at";
constexpr const char* kNamespace = "plane_name = ?1 AND owner_key = ?2 AND root_skill_id = ?3";

SkillDataKeyRecord ReadSkillDataKey(sqlite3_stmt* statement) {
  SkillDataKeyRecord row;
  row.plane_name = ToColumnText(statement, 0);
  row.owner_key = ToColumnText(statement, 1);
  row.root_skill_id = ToColumnText(statement, 2);
  row.key_sha256 = ToColumnText(statement, 3);
  row.block_id = ToColumnText(statement, 4);
  row.bytes = sqlite3_column_int64(statement, 5);
  row.expires_at = sqlite3_column_int64(statement, 6);
  row.updated_at = ToColumnText(statement, 7);
  return row;
}

void BindNamespace(SqliteStatement& statement, const std::string& plane_name,
                   const std::string& owner_key, const std::string& root_skill_id) {
  statement.BindText(1, plane_name);
  statement.BindText(2, owner_key);
  statement.BindText(3, root_skill_id);
}

}  // namespace

std::optional<SkillDataKeyRecord> ControllerStore::LoadSkillDataKey(
    const std::string& plane_name, const std::string& owner_key,
    const std::string& root_skill_id, const std::string& key_sha256) const {
  SqliteStatement statement(AsSqlite(db_), std::string("SELECT ") + kSkillDataKeyColumns +
                                               " FROM skill_data_keys WHERE " + kNamespace +
                                               " AND key_sha256 = ?4;");
  BindNamespace(statement, plane_name, owner_key, root_skill_id);
  statement.BindText(4, key_sha256);
  if (!statement.StepRow()) return std::nullopt;
  return ReadSkillDataKey(statement.raw());
}

bool ControllerStore::UpsertSkillDataKey(const SkillDataKeyRecord& row, std::int64_t now_ms,
                                         int max_live_keys) {
  const std::string live = "(expires_at = 0 OR expires_at > ?4)";
  // Each statement ends before COMMIT or ROLLBACK.
  const auto count = [&](const std::string& condition) {
    SqliteStatement statement(AsSqlite(db_), std::string("SELECT COUNT(*) FROM skill_data_keys "
                                                         "WHERE ") +
                                                 kNamespace + " AND " + live + condition + ";");
    BindNamespace(statement, row.plane_name, row.owner_key, row.root_skill_id);
    statement.BindInt64(4, now_ms);
    if (!condition.empty()) statement.BindText(5, row.key_sha256);
    return statement.StepRow() ? sqlite3_column_int64(statement.raw(), 0) : 0;
  };
  Exec(AsSqlite(db_), "BEGIN IMMEDIATE;");
  try {
    if (count(" AND key_sha256 = ?5") == 0 && count("") >= max_live_keys) {
      Exec(AsSqlite(db_), "ROLLBACK;");
      return false;
    }
    {
      SqliteStatement upsert(
          AsSqlite(db_),
          std::string("INSERT INTO skill_data_keys(") + kSkillDataKeyColumns +
              ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, CURRENT_TIMESTAMP) "
              "ON CONFLICT(plane_name, owner_key, root_skill_id, key_sha256) DO UPDATE SET "
              "block_id = excluded.block_id, bytes = excluded.bytes, "
              "expires_at = excluded.expires_at, updated_at = excluded.updated_at;");
      BindNamespace(upsert, row.plane_name, row.owner_key, row.root_skill_id);
      upsert.BindText(4, row.key_sha256);
      upsert.BindText(5, row.block_id);
      upsert.BindInt64(6, row.bytes);
      upsert.BindInt64(7, row.expires_at);
      upsert.StepDone();
    }
    Exec(AsSqlite(db_), "COMMIT;");
    return true;
  } catch (...) {
    Exec(AsSqlite(db_), "ROLLBACK;");
    throw;
  }
}

std::vector<SkillDataKeyRecord> ControllerStore::LoadExpiredSkillDataKeys(
    const std::string& plane_name, const std::string& owner_key,
    const std::string& root_skill_id, std::int64_t now_ms, int limit) const {
  SqliteStatement statement(AsSqlite(db_),
                            std::string("SELECT ") + kSkillDataKeyColumns +
                                " FROM skill_data_keys WHERE " + kNamespace +
                                " AND expires_at > 0 AND expires_at <= ?4 "
                                "ORDER BY expires_at LIMIT ?5;");
  BindNamespace(statement, plane_name, owner_key, root_skill_id);
  statement.BindInt64(4, now_ms);
  statement.BindInt(5, limit);
  std::vector<SkillDataKeyRecord> rows;
  while (statement.StepRow()) rows.push_back(ReadSkillDataKey(statement.raw()));
  return rows;
}

bool ControllerStore::DeleteSkillDataKey(const std::string& plane_name,
                                         const std::string& owner_key,
                                         const std::string& root_skill_id,
                                         const std::string& key_sha256) {
  SqliteStatement statement(AsSqlite(db_), std::string("DELETE FROM skill_data_keys WHERE ") +
                                               kNamespace + " AND key_sha256 = ?4;");
  BindNamespace(statement, plane_name, owner_key, root_skill_id);
  statement.BindText(4, key_sha256);
  statement.StepDone();
  return sqlite3_changes(AsSqlite(db_)) == 1;
}

}  // namespace naim
