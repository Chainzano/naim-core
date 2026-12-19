#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

namespace naim {

class ControllerSettingsRepository final {
 public:
  explicit ControllerSettingsRepository(sqlite3* db);

  std::optional<std::string> LoadSetting(const std::string& setting_key) const;
  void UpsertSetting(const std::string& setting_key, const std::string& setting_value);
  void InsertSettingIfMissing(const std::string& setting_key, const std::string& setting_value);
  bool DeleteSetting(const std::string& setting_key);
  // Gives the deleted keys, without the prefix.
  std::vector<std::string> DeleteSettingsWithPrefix(const std::string& prefix);

 private:
  sqlite3* db_ = nullptr;
};

}  // namespace naim
