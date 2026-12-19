#include "naim/state/store_transaction.h"

#include "naim/state/sqlite_store_support.h"

namespace naim {

StoreTransaction::StoreTransaction(sqlite3* db) : db_(db) {
  sqlite_store_support::Exec(db_, "BEGIN IMMEDIATE TRANSACTION;");
  active_ = true;
}

StoreTransaction::~StoreTransaction() {
  if (active_) {
    // Keep the first error. If this fails, SQLite rolls back when the store closes.
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
  }
}

void StoreTransaction::Commit() {
  sqlite_store_support::Exec(db_, "COMMIT;");
  active_ = false;
}

}  // namespace naim
