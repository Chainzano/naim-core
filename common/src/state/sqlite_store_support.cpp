#include "naim/state/sqlite_store_support.h"

#include <stdexcept>

#include "naim/state/sqlite_statement.h"

namespace naim::sqlite_store_support {

namespace {

using Statement = SqliteStatement;

}  // namespace

std::string ToColumnText(sqlite3_stmt* statement, int column_index) {
  const unsigned char* text = sqlite3_column_text(statement, column_index);
  if (text == nullptr) {
    return "";
  }
  return reinterpret_cast<const char*>(text);
}

std::optional<int> ToOptionalColumnInt(sqlite3_stmt* statement, int column_index) {
  if (sqlite3_column_type(statement, column_index) == SQLITE_NULL) {
    return std::nullopt;
  }
  return sqlite3_column_int(statement, column_index);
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

bool TableHasColumn(sqlite3* db, const std::string& table_name, const std::string& column_name) {
  Statement statement(db, "PRAGMA table_info(" + table_name + ");");
  while (statement.StepRow()) {
    if (ToColumnText(statement.raw(), 1) == column_name) {
      return true;
    }
  }
  return false;
}

void EnsureColumn(
    sqlite3* db,
    const std::string& table_name,
    const std::string& column_name,
    const std::string& definition_sql) {
  if (TableHasColumn(db, table_name, column_name)) {
    return;
  }
  Exec(db, "ALTER TABLE " + table_name + " ADD COLUMN " + definition_sql + ";");
}

void EnsureAccessKeySchema(sqlite3* db) {
  Exec(db,
       "CREATE TABLE IF NOT EXISTS service_accounts ("
       "id TEXT PRIMARY KEY,"
       "name TEXT NOT NULL UNIQUE,"
       "token_hash TEXT NOT NULL UNIQUE,"
       "owner_user_id INTEGER,"
       "plane_name TEXT NOT NULL DEFAULT '',"
       "scopes_json TEXT NOT NULL DEFAULT '[]',"
       "expires_at TEXT NOT NULL,"
       "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
       "rotated_at TEXT NOT NULL DEFAULT '',"
       "revoked_at TEXT NOT NULL DEFAULT '',"
       "last_used_at TEXT NOT NULL DEFAULT '',"
       "policy_json TEXT NOT NULL DEFAULT '{}',"
       "revision INTEGER NOT NULL DEFAULT 1,"
       "disabled INTEGER NOT NULL DEFAULT 0,"
       "prefix TEXT NOT NULL DEFAULT '',"
       "FOREIGN KEY (owner_user_id) REFERENCES users(id) ON DELETE CASCADE);");
  EnsureColumn(db, "service_accounts", "policy_json",
               "policy_json TEXT NOT NULL DEFAULT '{}'");
  EnsureColumn(db, "service_accounts", "revision",
               "revision INTEGER NOT NULL DEFAULT 1");
  EnsureColumn(db, "service_accounts", "disabled",
               "disabled INTEGER NOT NULL DEFAULT 0");
  EnsureColumn(db, "service_accounts", "prefix",
               "prefix TEXT NOT NULL DEFAULT ''");
  Exec(db,
       "CREATE INDEX IF NOT EXISTS service_accounts_owner "
       "ON service_accounts(owner_user_id);");
}

sqlite3* AsSqlite(void* db) {
  return static_cast<sqlite3*>(db);
}

NodeAvailabilityOverride AvailabilityOverrideFromStatement(sqlite3_stmt* statement) {
  NodeAvailabilityOverride availability_override;
  availability_override.node_name = ToColumnText(statement, 0);
  availability_override.availability = ParseNodeAvailability(ToColumnText(statement, 1));
  availability_override.status_message = ToColumnText(statement, 2);
  availability_override.updated_at = ToColumnText(statement, 3);
  return availability_override;
}

}  // namespace naim::sqlite_store_support
