#pragma once

#include <string>
#include <string_view>

#include <sqlite3.h>

namespace naim::sqlite_store_schema {

void InitializeSchema(sqlite3* db, std::string_view bootstrap_sql);

}  // namespace naim::sqlite_store_schema
