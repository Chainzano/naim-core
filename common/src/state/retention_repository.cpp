#include "naim/state/retention_repository.h"

#include <algorithm>
#include <charconv>

#include "naim/state/controller_settings_repository.h"

namespace naim {
namespace {

constexpr const char* kProxyAssignments = "retention.proxy_assignments";
constexpr const char* kEvents = "retention.events";

}  // namespace

RetentionRepository::RetentionRepository(sqlite3* db) : db_(db) {}

RetentionSettings RetentionRepository::Load() const {
  const RetentionSettings defaults;
  return {.proxy_assignments = Read(kProxyAssignments, defaults.proxy_assignments),
          .events = Read(kEvents, defaults.events)};
}

void RetentionRepository::Save(const RetentionSettings& settings) {
  ControllerSettingsRepository repository(db_);
  for (const auto& [key, value] : ValuesOf(settings)) {
    if (repository.LoadSetting(key) != value) {
      repository.UpsertSetting(key, value);
    }
  }
}

void RetentionRepository::SaveMissing(const RetentionSettings& settings) {
  ControllerSettingsRepository repository(db_);
  for (const auto& [key, value] : ValuesOf(settings)) {
    // Without this check each command waits for the writers of the database.
    if (!repository.LoadSetting(key)) {
      repository.InsertSettingIfMissing(key, value);
    }
  }
}

std::map<std::string, std::string> RetentionRepository::ValuesOf(
    const RetentionSettings& settings) {
  return {{kProxyAssignments,
           std::to_string(std::max(RetentionSettings::kMinimumProxyAssignments,
                                   settings.proxy_assignments))},
          {kEvents,
           std::to_string(std::max(RetentionSettings::kMinimumEvents, settings.events))}};
}

std::int64_t RetentionRepository::Read(const std::string& key, std::int64_t fallback) const {
  const auto text = ControllerSettingsRepository(db_).LoadSetting(key);
  std::int64_t value = fallback;
  if (text) {
    std::from_chars(text->data(), text->data() + text->size(), value);
  }
  return value;
}

}  // namespace naim
