#include "naim/state/network_snapshot_repository.h"

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

using sqlite_store_support::Exec;

namespace {

using Statement = SqliteStatement;

}  // namespace

NetworkSnapshotRepository::NetworkSnapshotRepository(sqlite3* db) : db_(db) {}

void NetworkSnapshotRepository::SaveNetworkSnapshot(
    const NetworkSnapshot& snapshot) {
  Statement statement(
      db_,
      "INSERT INTO network_snapshots("
      "captured_at_ms, controller_name, payload_json"
      ") VALUES(?1, ?2, ?3);");
  statement.BindInt64(1, snapshot.captured_at_ms);
  statement.BindText(2, snapshot.controller_name);
  statement.BindText(
      3, nlohmann::json(SerializeNetworkSnapshot(snapshot)).dump());
  statement.StepDone();
}

void NetworkSnapshotRepository::SaveLatestNetworkSnapshot(
    const NetworkSnapshot& snapshot) {
  // Keep only the newest capture: drop any stored rows and insert this one,
  // atomically, so a latest-first read always sees exactly one capture.
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    Statement delete_statement(db_, "DELETE FROM network_snapshots;");
    delete_statement.StepDone();
    Statement insert_statement(
        db_,
        "INSERT INTO network_snapshots("
        "captured_at_ms, controller_name, payload_json"
        ") VALUES(?1, ?2, ?3);");
    insert_statement.BindInt64(1, snapshot.captured_at_ms);
    insert_statement.BindText(2, snapshot.controller_name);
    insert_statement.BindText(
        3, nlohmann::json(SerializeNetworkSnapshot(snapshot)).dump());
    insert_statement.StepDone();
    Exec(db_, "COMMIT;");
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

std::optional<NetworkSnapshot>
NetworkSnapshotRepository::LoadLatestNetworkSnapshot() const {
  Statement statement(
      db_,
      "SELECT payload_json FROM network_snapshots "
      "ORDER BY captured_at_ms DESC, id DESC LIMIT 1;");
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  const unsigned char* text = sqlite3_column_text(statement.raw(), 0);
  if (text == nullptr) {
    return std::nullopt;
  }
  const nlohmann::json payload =
      nlohmann::json::parse(reinterpret_cast<const char*>(text), nullptr, false);
  if (payload.is_discarded()) {
    return std::nullopt;
  }
  return ParseNetworkSnapshot(payload);
}

}  // namespace naim