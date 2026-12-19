#pragma once

#include <sqlite3.h>

namespace naim {

// One transaction of a ControllerStore. Without Commit, the destructor
// restores the records. Do not call a store method that starts a transaction
// of its own while this one is active.
class StoreTransaction final {
 public:
  explicit StoreTransaction(sqlite3* db);
  ~StoreTransaction();

  StoreTransaction(const StoreTransaction&) = delete;
  StoreTransaction& operator=(const StoreTransaction&) = delete;

  void Commit();

 private:
  sqlite3* db_;
  bool active_ = false;
};

}  // namespace naim
