#pragma once

#include <cstdint>
#include <string>

#include <sqlite3.h>

#include "naim/state/retention_settings.h"

namespace naim {

// The retention of a state database is in the database, because each store that
// adds a row can remove old ones. The control node saves it at its start.
class RetentionRepository final {
 public:
  explicit RetentionRepository(sqlite3* db);

  RetentionSettings Load() const;
  // Writes only a value that changes.
  void Save(const RetentionSettings& settings);

 private:
  std::int64_t Read(const std::string& key, std::int64_t fallback) const;
  void Write(const std::string& key, std::int64_t value);

  sqlite3* db_ = nullptr;
};

}  // namespace naim
