#include "naim/runtime/office/office_database.h"

#include <memory>
#include <stdexcept>

namespace naim::office {

namespace {

using StatementPtr = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

}  // namespace

OfficeDatabase::OfficeDatabase(const std::filesystem::path& path) {
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path());
  }
  if (sqlite3_open(path.string().c_str(), &db_) != SQLITE_OK) {
    const std::string message = db_ != nullptr ? sqlite3_errmsg(db_) : "out of memory";
    sqlite3_close(db_);
    db_ = nullptr;
    throw std::runtime_error("cannot open office database: " + message);
  }
  sqlite3_busy_timeout(db_, 5000);
  ExecScript("PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON; PRAGMA synchronous=NORMAL;");
}

OfficeDatabase::~OfficeDatabase() { sqlite3_close(db_); }

void OfficeDatabase::ExecScript(const std::string& sql) {
  char* error = nullptr;
  if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
    const std::string message = error != nullptr ? error : "unknown error";
    sqlite3_free(error);
    throw std::runtime_error("office database: " + message);
  }
}

sqlite3_stmt* OfficeDatabase::Prepare(const std::string& sql,
                                      const std::vector<Value>& params) {
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
    throw std::runtime_error(std::string("office database: ") + sqlite3_errmsg(db_));
  }
  for (std::size_t i = 0; i < params.size(); ++i) {
    const int index = static_cast<int>(i) + 1;
    const auto& value = params[i];
    if (std::holds_alternative<std::int64_t>(value)) {
      sqlite3_bind_int64(statement, index, std::get<std::int64_t>(value));
    } else if (std::holds_alternative<std::string>(value)) {
      const auto& text = std::get<std::string>(value);
      sqlite3_bind_text(statement, index, text.c_str(), static_cast<int>(text.size()),
                        SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(statement, index);
    }
  }
  return statement;
}

std::int64_t OfficeDatabase::Exec(const std::string& sql, const std::vector<Value>& params) {
  StatementPtr statement(Prepare(sql, params), &sqlite3_finalize);
  const int rc = sqlite3_step(statement.get());
  if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
    throw std::runtime_error(std::string("office database: ") + sqlite3_errmsg(db_));
  }
  return sqlite3_changes(db_);
}

std::vector<nlohmann::json> OfficeDatabase::Query(const std::string& sql,
                                                  const std::vector<Value>& params) {
  StatementPtr statement(Prepare(sql, params), &sqlite3_finalize);
  std::vector<nlohmann::json> rows;
  for (;;) {
    const int rc = sqlite3_step(statement.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      throw std::runtime_error(std::string("office database: ") + sqlite3_errmsg(db_));
    }
    nlohmann::json row = nlohmann::json::object();
    const int columns = sqlite3_column_count(statement.get());
    for (int column = 0; column < columns; ++column) {
      const std::string name = sqlite3_column_name(statement.get(), column);
      switch (sqlite3_column_type(statement.get(), column)) {
        case SQLITE_INTEGER:
          row[name] = static_cast<std::int64_t>(sqlite3_column_int64(statement.get(), column));
          break;
        case SQLITE_NULL:
          row[name] = nullptr;
          break;
        default: {
          const auto* text =
              reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), column));
          row[name] = text != nullptr ? std::string(text) : std::string();
        }
      }
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

std::optional<nlohmann::json> OfficeDatabase::QueryOne(const std::string& sql,
                                                       const std::vector<Value>& params) {
  auto rows = Query(sql, params);
  if (rows.empty()) {
    return std::nullopt;
  }
  return std::move(rows.front());
}

std::int64_t OfficeDatabase::LastInsertId() const { return sqlite3_last_insert_rowid(db_); }

}  // namespace naim::office
