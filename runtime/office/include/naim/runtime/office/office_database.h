#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace naim::office {

// A thin SQLite connection. Rows come back as JSON objects with the column
// names as keys. The caller serializes access.
class OfficeDatabase final {
 public:
  using Value = std::variant<std::nullptr_t, std::int64_t, std::string>;

  explicit OfficeDatabase(const std::filesystem::path& path);
  ~OfficeDatabase();

  OfficeDatabase(const OfficeDatabase&) = delete;
  OfficeDatabase& operator=(const OfficeDatabase&) = delete;

  void ExecScript(const std::string& sql);
  // Runs one statement. Returns the number of changed rows.
  std::int64_t Exec(const std::string& sql, const std::vector<Value>& params = {});
  std::vector<nlohmann::json> Query(const std::string& sql,
                                    const std::vector<Value>& params = {});
  std::optional<nlohmann::json> QueryOne(const std::string& sql,
                                         const std::vector<Value>& params = {});
  std::int64_t LastInsertId() const;

 private:
  sqlite3_stmt* Prepare(const std::string& sql, const std::vector<Value>& params);

  sqlite3* db_ = nullptr;
};

}  // namespace naim::office
