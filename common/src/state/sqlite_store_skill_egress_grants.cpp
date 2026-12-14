#include "naim/state/sqlite_store.h"

#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

namespace {

using sqlite_store_support::AsSqlite;
using sqlite_store_support::Exec;
using sqlite_store_support::ToColumnText;

constexpr const char* kGrantColumns =
    "grant_id, plane_name, skill_id, package_sha256, authorization_json, egress_json, "
    "issuer_device_id, expires_at_ms, created_at, revoked_at, issuer_principal, owner_principal";

SkillEgressGrantRecord ReadSkillEgressGrant(sqlite3_stmt* statement) {
  SkillEgressGrantRecord row;
  row.grant_id = ToColumnText(statement, 0);
  row.plane_name = ToColumnText(statement, 1);
  row.skill_id = ToColumnText(statement, 2);
  row.package_sha256 = ToColumnText(statement, 3);
  row.authorization_json = ToColumnText(statement, 4);
  row.egress_json = ToColumnText(statement, 5);
  row.issuer_device_id = ToColumnText(statement, 6);
  row.expires_at_ms = sqlite3_column_int64(statement, 7);
  row.created_at = ToColumnText(statement, 8);
  row.revoked_at = ToColumnText(statement, 9);
  row.issuer_principal = ToColumnText(statement, 10);
  row.owner_principal = ToColumnText(statement, 11);
  return row;
}

}  // namespace

void ControllerStore::InsertSkillEgressGrant(const SkillEgressGrantRecord& grant) {
  Exec(AsSqlite(db_), "BEGIN IMMEDIATE;");
  try {
    {
      SqliteStatement revoke(AsSqlite(db_),
                             "UPDATE skill_egress_grants SET revoked_at = CURRENT_TIMESTAMP "
                             "WHERE plane_name = ?1 AND skill_id = ?2 AND package_sha256 = ?3 "
                             "AND revoked_at = '' AND grant_id <> ?4 AND owner_principal = ?5;");
      revoke.BindText(1, grant.plane_name);
      revoke.BindText(2, grant.skill_id);
      revoke.BindText(3, grant.package_sha256);
      revoke.BindText(4, grant.grant_id);
      revoke.BindText(5, grant.owner_principal);
      revoke.StepDone();
    }
    {
      SqliteStatement insert(AsSqlite(db_),
                             std::string("INSERT INTO skill_egress_grants(") + kGrantColumns +
                                 ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, CURRENT_TIMESTAMP, '', ?9, ?10);");
      insert.BindText(1, grant.grant_id);
      insert.BindText(2, grant.plane_name);
      insert.BindText(3, grant.skill_id);
      insert.BindText(4, grant.package_sha256);
      insert.BindText(5, grant.authorization_json);
      insert.BindText(6, grant.egress_json);
      insert.BindText(7, grant.issuer_device_id);
      insert.BindInt64(8, grant.expires_at_ms);
      insert.BindText(9, grant.issuer_principal);
      insert.BindText(10, grant.owner_principal);
      insert.StepDone();
    }
    Exec(AsSqlite(db_), "COMMIT;");
  } catch (...) {
    Exec(AsSqlite(db_), "ROLLBACK;");
    throw;
  }
}

std::vector<SkillEgressGrantRecord> ControllerStore::LoadSkillEgressGrants(
    const std::string& plane_name, const std::string& skill_id) const {
  SqliteStatement statement(AsSqlite(db_),
                            std::string("SELECT ") + kGrantColumns +
                                " FROM skill_egress_grants WHERE plane_name = ?1 AND skill_id = ?2 "
                                "ORDER BY created_at DESC, grant_id LIMIT 100;");
  statement.BindText(1, plane_name);
  statement.BindText(2, skill_id);
  std::vector<SkillEgressGrantRecord> rows;
  while (statement.StepRow()) rows.push_back(ReadSkillEgressGrant(statement.raw()));
  return rows;
}

std::optional<SkillEgressGrantRecord> ControllerStore::LoadActiveSkillEgressGrant(
    const std::string& plane_name, const std::string& skill_id,
    const std::string& package_sha256, std::int64_t now_ms) const {
  SqliteStatement statement(AsSqlite(db_),
                            std::string("SELECT ") + kGrantColumns +
                                " FROM skill_egress_grants WHERE plane_name = ?1 AND skill_id = ?2 "
                                "AND package_sha256 = ?3 AND revoked_at = '' AND expires_at_ms > ?4 "
                                "ORDER BY created_at DESC LIMIT 1;");
  statement.BindText(1, plane_name);
  statement.BindText(2, skill_id);
  statement.BindText(3, package_sha256);
  statement.BindInt64(4, now_ms);
  if (!statement.StepRow()) return std::nullopt;
  return ReadSkillEgressGrant(statement.raw());
}

bool ControllerStore::RevokeSkillEgressGrant(const std::string& plane_name,
                                             const std::string& skill_id,
                                             const std::string& grant_id) {
  SqliteStatement statement(AsSqlite(db_),
                            "UPDATE skill_egress_grants SET revoked_at = CURRENT_TIMESTAMP "
                            "WHERE plane_name = ?1 AND skill_id = ?2 AND grant_id = ?3 "
                            "AND revoked_at = '';");
  statement.BindText(1, plane_name);
  statement.BindText(2, skill_id);
  statement.BindText(3, grant_id);
  statement.StepDone();
  return sqlite3_changes(AsSqlite(db_)) == 1;
}

}  // namespace naim
