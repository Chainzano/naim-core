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
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  // A local command saves its own values only when the database has none.
  store.SaveMissingRetention({.proxy_assignments = 1, .events = 1});
  store.SaveMissingRetention({.proxy_assignments = 500, .events = 5000});
  Expect(store.LoadControllerSetting("retention.proxy_assignments") == "100" &&
             store.LoadControllerSetting("retention.events") == "1000",
         "a command replaces the saved retention");
  store.SaveRetention({.events = 2000});
  Expect(store.LoadControllerSetting("retention.events") == "2000",
         "the control node does not save its retention");
  store.SaveRetention({.events = 1000});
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
  std::error_code error;
  std::filesystem::remove(db_path, error);
  return 0;
}
