#include "naim/state/sqlite_store.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace {

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int event_repository_tests() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto db_path = std::filesystem::temp_directory_path() /
                       ("naim-event-retention-tests-" + std::to_string(suffix) + ".sqlite");
  setenv("NAIM_EVENT_LOG_RETENTION_CAPACITY", "1000", 1);
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  for (int index = 0; index < 1088; ++index) {
    naim::EventRecord event;
    event.category = "retention-test";
    event.event_type = "sample";
    event.severity = "info";
    event.message = std::to_string(index);
    event.payload_json = "{}";
    store.AppendEvent(event);
  }
  const auto events = store.LoadEvents(
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::optional<std::string>("retention-test"),
      2000,
      std::nullopt,
      true);
  Expect(events.size() >= 1000, "event retention should preserve configured capacity");
  Expect(events.size() <= 1064, "event retention should bound cleanup interval overshoot");
  Expect(events.front().id > 1, "event retention should prune the oldest events");
  unsetenv("NAIM_EVENT_LOG_RETENTION_CAPACITY");
  std::error_code error;
  std::filesystem::remove(db_path, error);
  return 0;
}
