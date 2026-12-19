#include "naim/control/host/hostd_session_store.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

#include <regex>
#include <stdexcept>

namespace naim::controller {
namespace {
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
constexpr auto Columns = "token,node_name,client_id,key_epoch,key_fingerprint,"
                         "expires_at,request_sequence,response_sequence";
HostdSession Read(sqlite3_stmt *row) {
  return {ToColumnText(row, 0),         ToColumnText(row, 1),
          ToColumnText(row, 2),         ToColumnText(row, 3),
          ToColumnText(row, 4),         ToColumnText(row, 5),
          sqlite3_column_int64(row, 6), sqlite3_column_int64(row, 7)};
}
class Transaction {
public:
  explicit Transaction(sqlite3 *database) : database_(database) {
    Exec(database_, "BEGIN IMMEDIATE");
  }
  ~Transaction() {
    if (!done_)
      sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void Commit() {
    Exec(database_, "COMMIT");
    done_ = true;
  }

private:
  sqlite3 *database_;
  bool done_ = false;
};
} // namespace

HostdSessionStore::HostdSessionStore(const std::string &path) {
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(path.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Worker session storage is unavailable.");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 5000);
  Exec(raw,
       "CREATE TABLE IF NOT EXISTS hostd_client_sessions("
       "token TEXT PRIMARY KEY,node_name TEXT NOT NULL,client_id TEXT NOT NULL,"
       "key_epoch TEXT NOT NULL,key_fingerprint TEXT NOT NULL,expires_at TEXT "
       "NOT NULL,"
       "active INTEGER NOT NULL CHECK(active IN(0,1)),"
       "request_sequence INTEGER NOT NULL DEFAULT 0 CHECK(request_sequence>=0),"
       "response_sequence INTEGER NOT NULL DEFAULT 0 "
       "CHECK(response_sequence>=0));"
       "CREATE UNIQUE INDEX IF NOT EXISTS hostd_client_sessions_active ON "
       "hostd_client_sessions(node_name,client_id) WHERE active=1;"
       "CREATE INDEX IF NOT EXISTS hostd_client_sessions_expiry ON "
       "hostd_client_sessions(expires_at);");
}

HostdSession HostdSessionStore::Open(const std::string &node,
                                     const std::string &public_key,
                                     const std::string &client, bool rotate,
                                     const std::string &now,
                                     const std::string &expires_at,
                                     const std::string &message) {
  if (!std::regex_match(client, std::regex("[a-f0-9]{32}")))
    throw std::invalid_argument("Use a signed worker client identifier.");
  Transaction transaction(db_.get());
  Statement host(
      db_.get(),
      "SELECT session_token FROM registered_hosts WHERE node_name=?1 AND "
      "public_key_base64=?2 AND registration_state='registered'");
  host.BindText(1, node);
  host.BindText(2, public_key);
  if (!host.StepRow())
    throw std::runtime_error("host node is not registered");
  auto epoch = ToColumnText(host.raw(), 0);
  if (epoch.empty())
    epoch = naim::RandomTokenBase64(32);
  const auto fingerprint = naim::ComputeKeyFingerprintHex(public_key);
  Statement cleanup(
      db_.get(), "DELETE FROM hostd_client_sessions WHERE expires_at<=?1 OR "
                 "(node_name=?2 AND (key_epoch<>?3 OR key_fingerprint<>?4))");
  cleanup.BindText(1, now);
  cleanup.BindText(2, node);
  cleanup.BindText(3, epoch);
  cleanup.BindText(4, fingerprint);
  cleanup.StepDone();
  std::optional<HostdSession> current;
  {
    Statement query(db_.get(),
                    std::string("SELECT ") + Columns +
                        " FROM hostd_client_sessions WHERE node_name=?1 AND "
                        "client_id=?2 AND active=1");
    query.BindText(1, node);
    query.BindText(2, client);
    if (query.StepRow())
      current = Read(query.raw());
  }
  if (!current || rotate) {
    Statement count(
        db_.get(),
        "SELECT COUNT(*) FROM hostd_client_sessions WHERE node_name=?1");
    count.BindText(1, node);
    count.StepRow();
    if (sqlite3_column_int64(count.raw(), 0) >= 8192)
      throw std::runtime_error(
          "The worker has too many recent client sessions.");
    Statement deactivate(db_.get(),
                         "UPDATE hostd_client_sessions SET active=0 WHERE "
                         "node_name=?1 AND client_id=?2 AND active=1");
    deactivate.BindText(1, node);
    deactivate.BindText(2, client);
    deactivate.StepDone();
    current = HostdSession{naim::RandomTokenBase64(32),
                           node,
                           client,
                           epoch,
                           fingerprint,
                           expires_at,
                           0,
                           0};
    Statement insert(
        db_.get(),
        "INSERT INTO "
        "hostd_client_sessions(token,node_name,client_id,key_epoch,key_"
        "fingerprint,expires_at,active) VALUES(?1,?2,?3,?4,?5,?6,1)");
    insert.BindText(1, current->token);
    insert.BindText(2, node);
    insert.BindText(3, client);
    insert.BindText(4, epoch);
    insert.BindText(5, fingerprint);
    insert.BindText(6, expires_at);
    insert.StepDone();
  } else {
    Statement refresh(
        db_.get(),
        "UPDATE hostd_client_sessions SET expires_at=?2 WHERE token=?1");
    refresh.BindText(1, current->token);
    refresh.BindText(2, expires_at);
    refresh.StepDone();
    current->expires_at = expires_at;
  }
  // This is the node's revocation epoch, never a client encryption token.
  // Existing node reset and registration paths clear it and revoke all clients.
  Statement touch(
      db_.get(),
      "UPDATE registered_hosts SET "
      "session_token=?2,session_state='connected',last_session_at=?3,session_"
      "expires_at=?4,status_message=?5 WHERE node_name=?1 AND "
      "public_key_base64=?6 AND registration_state='registered'");
  touch.BindText(1, node);
  touch.BindText(2, epoch);
  touch.BindText(3, now);
  touch.BindText(4, expires_at);
  touch.BindText(5, message);
  touch.BindText(6, public_key);
  touch.StepDone();
  transaction.Commit();
  return *current;
}

std::optional<HostdSession> HostdSessionStore::Authenticate(
    const std::string &node, const std::string &token, const std::string &now) {
  Statement query(db_.get(),
                  std::string("SELECT ") + Columns +
                      " FROM hostd_client_sessions WHERE node_name=?1 AND "
                      "token=?2 AND active=1 AND expires_at>?3");
  query.BindText(1, node);
  query.BindText(2, token);
  query.BindText(3, now);
  if (!query.StepRow())
    return std::nullopt;
  return Read(query.raw());
}

void HostdSessionStore::UpdateHeartbeat(const HostdSession &session,
                                        const std::string &state,
                                        const std::string &message,
                                        const std::string &now,
                                        const std::string &expires_at) {
  Statement update(
      db_.get(),
      "UPDATE registered_hosts SET session_state=?3,status_message=?4,"
      "last_heartbeat_at=?5,last_session_at=?5,session_expires_at=?6,"
      "updated_at=CURRENT_TIMESTAMP WHERE node_name=?1 AND session_token=?2 "
      "AND registration_state='registered'");
  update.BindText(1, session.node);
  update.BindText(2, session.epoch);
  update.BindText(3, state);
  update.BindText(4, message);
  update.BindText(5, now);
  update.BindText(6, expires_at);
  update.StepDone();
  if (sqlite3_changes(db_.get()) != 1)
    throw std::runtime_error("invalid or missing host session");
}

void HostdSessionStore::UpdateInventory(const HostdSession &session,
                                        const std::string &role,
                                        const std::string &reason,
                                        const std::string &now,
                                        const std::string &capabilities,
                                        std::optional<bool> storage_role) {
  Statement update(db_.get(),
                   "UPDATE registered_hosts SET derived_role=?3,role_reason=?4,"
                   "last_inventory_scan_at=?5,capabilities_json=?6,"
                   "storage_role_enabled=COALESCE(?7,storage_role_enabled),updated_at="
                   "CURRENT_TIMESTAMP "
                   "WHERE node_name=?1 AND session_token=?2 AND "
                   "registration_state='registered'");
  update.BindText(1, session.node);
  update.BindText(2, session.epoch);
  update.BindText(3, role);
  update.BindText(4, reason);
  update.BindText(5, now);
  update.BindText(6, capabilities);
  update.BindOptionalInt(7, storage_role);
  update.StepDone();
  if (sqlite3_changes(db_.get()) != 1)
    throw std::runtime_error("invalid or missing host session");
}

void HostdSessionStore::ConsumeRequest(const HostdSession &session,
                                       std::int64_t sequence,
                                       const std::string &now,
                                       const std::string &expires_at) {
  if (sequence <= 0)
    throw std::runtime_error("stale or replayed host session request");
  Statement update(
      db_.get(),
      "UPDATE hostd_client_sessions SET request_sequence=?2,expires_at=?3 "
      "WHERE token=?1 AND active=1 AND request_sequence<?2 AND expires_at>?4 "
      "AND EXISTS(SELECT 1 FROM registered_hosts h WHERE "
      "h.node_name=hostd_client_sessions.node_name AND "
      "h.registration_state='registered' AND "
      "h.session_token=hostd_client_sessions.key_epoch)");
  update.BindText(1, session.token);
  update.BindInt64(2, sequence);
  update.BindText(3, expires_at);
  update.BindText(4, now);
  update.StepDone();
  if (sqlite3_changes(db_.get()) != 1)
    throw std::runtime_error("stale or replayed host session request");
}

std::int64_t HostdSessionStore::NextResponse(const HostdSession &session,
                                             const std::string &now) {
  // A retired token can finish a request authenticated before its own rekey.
  // It cannot authenticate another request. Node revocation still stops it.
  Statement update(
      db_.get(),
      "UPDATE hostd_client_sessions SET response_sequence=response_sequence+1 "
      "WHERE token=?1 AND expires_at>?2 "
      "AND EXISTS(SELECT 1 FROM registered_hosts h WHERE "
      "h.node_name=hostd_client_sessions.node_name AND "
      "h.registration_state='registered' AND "
      "h.session_token=hostd_client_sessions.key_epoch) RETURNING "
      "response_sequence");
  update.BindText(1, session.token);
  update.BindText(2, now);
  if (!update.StepRow())
    throw std::runtime_error("invalid or missing host session");
  return sqlite3_column_int64(update.raw(), 0);
}
} // namespace naim::controller
