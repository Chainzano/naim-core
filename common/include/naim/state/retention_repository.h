#pragma once

#include <cstdint>
#include <map>
#include <string>

#include <sqlite3.h>

#include "naim/state/retention_settings.h"

namespace naim {

// The retention of a state database is in the database, because each store that
// adds a row can remove old ones. The control node saves it at its start, and a
// local command uses the saved values. Before the first start of a control node,
// the first command of naim-controller saves its own values.
class RetentionRepository final {
 public:
  explicit RetentionRepository(sqlite3* db);

  RetentionSettings Load() const;
  // Writes only a value that changes.
  void Save(const RetentionSettings& settings);
  // Keeps the values that the database has.
  void SaveMissing(const RetentionSettings& settings);

 private:
  std::int64_t Read(const std::string& key, std::int64_t fallback) const;
  // The rows of the settings, with the minimum values.
  static std::map<std::string, std::string> ValuesOf(const RetentionSettings& settings);

  sqlite3* db_ = nullptr;
};

}  // namespace naim
