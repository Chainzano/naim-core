#pragma once

#include <string>
#include <string_view>

#include <sqlite3.h>

namespace naim::sqlite_store_schema {

// Highest schema version this build can apply. Schema evolution happens in
// version-gated C++ blocks inside InitializeSchema (the source of truth);
// bump this constant together with a new version block.
inline constexpr int kCurrentSchemaVersion = 3;

void InitializeSchema(sqlite3* db, std::string_view bootstrap_sql);

// Initializes the controller schema on an already-open SQLite connection.
void InitializeControllerSchema(sqlite3* db);

}  // namespace naim::sqlite_store_schema
