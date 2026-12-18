#include "naim/connector/connector_store.h"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim::connector_server {

namespace {

using Statement = naim::SqliteStatement;
using sqlite_store_support::Exec;
using sqlite_store_support::ToColumnText;

constexpr const char* kBootstrapSql = R"SQL(
PRAGMA journal_mode=WAL;
PRAGMA foreign_keys=ON;

CREATE TABLE IF NOT EXISTS connector_nodes (
    node_name TEXT PRIMARY KEY,
    access_token TEXT NOT NULL DEFAULT '',
    ping INTEGER NOT NULL DEFAULT 0,
    total_load REAL NOT NULL DEFAULT 0.0,
    state TEXT NOT NULL DEFAULT 'unknown',
    status_json TEXT NOT NULL DEFAULT '{}',
    first_seen_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    last_seen_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
);

CREATE TABLE IF NOT EXISTS connector_node_pairs (
    pair_id INTEGER PRIMARY KEY AUTOINCREMENT,
    overload_node TEXT NOT NULL,
    free_node TEXT NOT NULL,
    status TEXT NOT NULL DEFAULT 'active',
    established_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    broken_at TEXT NOT NULL DEFAULT ''
);

CREATE INDEX IF NOT EXISTS idx_connector_pairs_overload
    ON connector_node_pairs(overload_node);
CREATE INDEX IF NOT EXISTS idx_connector_pairs_free
    ON connector_node_pairs(free_node);
CREATE INDEX IF NOT EXISTS idx_connector_pairs_status
    ON connector_node_pairs(status);

CREATE TABLE IF NOT EXISTS connector_node_status (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    node_name TEXT NOT NULL,
    ping INTEGER NOT NULL DEFAULT 0,
    total_load REAL NOT NULL DEFAULT 0.0,
    status_json TEXT NOT NULL DEFAULT '{}',
    created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
);

CREATE INDEX IF NOT EXISTS idx_connector_status_node
    ON connector_node_status(node_name, created_at);
)SQL";

ConnectorNodeRecord NodeFromStatement(sqlite3_stmt* statement) {
  ConnectorNodeRecord node;
  node.node_name = ToColumnText(statement, 0);
  node.access_token = ToColumnText(statement, 1);
  node.ping = sqlite3_column_int(statement, 2);
  node.total_load = sqlite3_column_double(statement, 3);
  node.state = ToColumnText(statement, 4);
  node.status_json = ToColumnText(statement, 5);
  node.first_seen_at = ToColumnText(statement, 6);
  node.last_seen_at = ToColumnText(statement, 7);
  node.updated_at = ToColumnText(statement, 8);
  return node;
}

ConnectorPairRecord PairFromStatement(sqlite3_stmt* statement) {
  ConnectorPairRecord pair;
  pair.id = sqlite3_column_int(statement, 0);
  pair.overload_node = ToColumnText(statement, 1);
  pair.free_node = ToColumnText(statement, 2);
  pair.status = ToColumnText(statement, 3);
  pair.established_at = ToColumnText(statement, 4);
  pair.broken_at = ToColumnText(statement, 5);
  return pair;
}

ConnectorStatusRecord StatusFromStatement(sqlite3_stmt* statement) {
  ConnectorStatusRecord record;
  record.id = sqlite3_column_int(statement, 0);
  record.node_name = ToColumnText(statement, 1);
  record.ping = sqlite3_column_int(statement, 2);
  record.total_load = sqlite3_column_double(statement, 3);
  record.status_json = ToColumnText(statement, 4);
  record.created_at = ToColumnText(statement, 5);
  return record;
}

}  // namespace

ConnectorStore::ConnectorStore(std::string db_path, int status_history_limit)
    : db_path_(std::move(db_path)), status_history_limit_(status_history_limit) {
  if (db_path_.empty()) {
    return;  // persistence disabled: no handle, all operations are no-ops
  }

  const std::filesystem::path path(db_path_);
  if (path.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
  }

  sqlite3* db = nullptr;
  if (sqlite3_open(db_path_.c_str(), &db) != SQLITE_OK) {
    const std::string message =
        db == nullptr ? "unknown sqlite open error" : sqlite3_errmsg(db);
    if (db != nullptr) {
      sqlite3_close(db);
    }
    throw std::runtime_error("failed to open connector sqlite db '" + db_path_ +
                             "': " + message);
  }
  if (sqlite3_busy_timeout(db, 10000) != SQLITE_OK) {
    const std::string message = sqlite3_errmsg(db);
    sqlite3_close(db);
    throw std::runtime_error(
        "failed to configure connector sqlite busy timeout for '" + db_path_ +
        "': " + message);
  }
  db_ = db;
  enabled_ = true;
}

ConnectorStore::~ConnectorStore() {
  if (db_ != nullptr) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

void ConnectorStore::Initialize() {
  if (!enabled_) {
    return;
  }
  Exec(db_, kBootstrapSql);
}

void ConnectorStore::UpsertNode(const ConnectorNodeRecord& node) {
  if (!enabled_) {
    return;
  }
  Statement statement(
      db_,
      "INSERT INTO connector_nodes("
      " node_name,"
      " access_token,"
      " ping,"
      " total_load,"
      " state,"
      " status_json,"
      " last_seen_at,"
      " updated_at"
      ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)"
      " ON CONFLICT(node_name) DO UPDATE SET"
      " access_token = excluded.access_token,"
      " ping = excluded.ping,"
      " total_load = excluded.total_load,"
      " state = excluded.state,"
      " status_json = excluded.status_json,"
      " last_seen_at = CURRENT_TIMESTAMP,"
      " updated_at = CURRENT_TIMESTAMP;");
  statement.BindText(1, node.node_name);
  statement.BindText(2, node.access_token);
  statement.BindInt(3, node.ping);
  statement.BindDouble(4, node.total_load);
  statement.BindText(5, node.state);
  statement.BindText(6, node.status_json);
  statement.StepDone();
}

void ConnectorStore::SetNodeState(const std::string& node_name,
                                  const std::string& state) {
  if (!enabled_) {
    return;
  }
  Statement statement(
      db_,
      "UPDATE connector_nodes SET state = ?2, updated_at = CURRENT_TIMESTAMP"
      " WHERE node_name = ?1;");
  statement.BindText(1, node_name);
  statement.BindText(2, state);
  statement.StepDone();
}

std::optional<ConnectorNodeRecord> ConnectorStore::LoadNode(
    const std::string& node_name) const {
  if (!enabled_) {
    return std::nullopt;
  }
  Statement statement(
      db_,
      "SELECT node_name, access_token, ping, total_load, state, status_json,"
      " first_seen_at, last_seen_at, updated_at"
      " FROM connector_nodes WHERE node_name = ?1;");
  statement.BindText(1, node_name);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return NodeFromStatement(statement.raw());
}

std::vector<ConnectorNodeRecord> ConnectorStore::LoadNodes() const {
  if (!enabled_) {
    return {};
  }
  Statement statement(
      db_,
      "SELECT node_name, access_token, ping, total_load, state, status_json,"
      " first_seen_at, last_seen_at, updated_at"
      " FROM connector_nodes ORDER BY node_name ASC;");
  std::vector<ConnectorNodeRecord> nodes;
  while (statement.StepRow()) {
    nodes.push_back(NodeFromStatement(statement.raw()));
  }
  return nodes;
}

int ConnectorStore::InsertPair(const std::string& overload_node,
                               const std::string& free_node) {
  if (!enabled_) {
    return -1;
  }
  Statement statement(
      db_,
      "INSERT INTO connector_node_pairs(overload_node, free_node, status, established_at)"
      " VALUES (?1, ?2, 'active', CURRENT_TIMESTAMP);");
  statement.BindText(1, overload_node);
  statement.BindText(2, free_node);
  statement.StepDone();
  return static_cast<int>(sqlite3_last_insert_rowid(db_));
}

int ConnectorStore::MarkPairBroken(const std::string& node_a,
                                   const std::string& node_b) {
  if (!enabled_) {
    return 0;
  }
  // A pair is stored as (overload, free) but we may be told the nodes in either
  // order, so match both orientations.
  Statement statement(
      db_,
      "UPDATE connector_node_pairs SET status = 'broken', broken_at = CURRENT_TIMESTAMP"
      " WHERE status = 'active'"
      " AND ((overload_node = ?1 AND free_node = ?2)"
      "  OR (overload_node = ?2 AND free_node = ?1));");
  statement.BindText(1, node_a);
  statement.BindText(2, node_b);
  statement.StepDone();
  return sqlite3_changes(db_);
}

std::vector<ConnectorPairRecord> ConnectorStore::LoadPairs(
    const std::optional<std::string>& status) const {
  if (!enabled_) {
    return {};
  }
  std::string sql =
      "SELECT pair_id, overload_node, free_node, status, established_at, broken_at"
      " FROM connector_node_pairs";
  if (status.has_value()) {
    sql += " WHERE status = ?1";
  }
  sql += " ORDER BY pair_id ASC;";
  Statement statement(db_, sql);
  if (status.has_value()) {
    statement.BindText(1, *status);
  }
  std::vector<ConnectorPairRecord> pairs;
  while (statement.StepRow()) {
    pairs.push_back(PairFromStatement(statement.raw()));
  }
  return pairs;
}

void ConnectorStore::AppendNodeStatus(const std::string& node_name, int ping,
                                      double total_load,
                                      const std::string& status_json) {
  if (!enabled_) {
    return;
  }
  {
    Statement statement(
        db_,
        "INSERT INTO connector_node_status(node_name, ping, total_load, status_json, created_at)"
        " VALUES (?1, ?2, ?3, ?4, CURRENT_TIMESTAMP);");
    statement.BindText(1, node_name);
    statement.BindInt(2, ping);
    statement.BindDouble(3, total_load);
    statement.BindText(4, status_json);
    statement.StepDone();
  }
  if (status_history_limit_ <= 0) {
    return;
  }
  // Keep only the newest `status_history_limit_` samples for this node. The id
  // tiebreaker makes the ordering deterministic when created_at shares a second.
  Statement prune(
      db_,
      "DELETE FROM connector_node_status"
      " WHERE node_name = ?1"
      " AND id NOT IN ("
      "   SELECT id FROM connector_node_status"
      "   WHERE node_name = ?1"
      "   ORDER BY created_at DESC, id DESC"
      "   LIMIT ?2"
      " );");
  prune.BindText(1, node_name);
  prune.BindInt(2, status_history_limit_);
  prune.StepDone();
}

std::vector<ConnectorStatusRecord> ConnectorStore::LoadNodeStatus(
    const std::string& node_name) const {
  if (!enabled_) {
    return {};
  }
  Statement statement(
      db_,
      "SELECT id, node_name, ping, total_load, status_json, created_at"
      " FROM connector_node_status WHERE node_name = ?1"
      " ORDER BY created_at DESC, id DESC;");
  statement.BindText(1, node_name);
  std::vector<ConnectorStatusRecord> rows;
  while (statement.StepRow()) {
    rows.push_back(StatusFromStatement(statement.raw()));
  }
  return rows;
}

}  // namespace naim::connector_server
