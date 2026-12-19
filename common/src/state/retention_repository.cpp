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
  Write(kProxyAssignments,
        std::max(RetentionSettings::kMinimumProxyAssignments, settings.proxy_assignments));
  Write(kEvents, std::max(RetentionSettings::kMinimumEvents, settings.events));
}

void RetentionRepository::SaveMissing(const RetentionSettings& settings) {
  Save({.proxy_assignments = Read(kProxyAssignments, settings.proxy_assignments),
        .events = Read(kEvents, settings.events)});
}

std::int64_t RetentionRepository::Read(const std::string& key, std::int64_t fallback) const {
  const auto text = ControllerSettingsRepository(db_).LoadSetting(key);
  std::int64_t value = fallback;
  if (text) {
    std::from_chars(text->data(), text->data() + text->size(), value);
  }
  return value;
}

void RetentionRepository::Write(const std::string& key, std::int64_t value) {
  ControllerSettingsRepository repository(db_);
  const auto text = std::to_string(value);
  if (repository.LoadSetting(key) != text) {
    repository.UpsertSetting(key, text);
  }
}

}  // namespace naim
