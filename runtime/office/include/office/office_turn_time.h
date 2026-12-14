#pragma once

#include <cstdint>
#include <string>

namespace naim::office {

// The current date and time for the model turns of the office, so that the
// orchestrator and the agents need no `system_time` action for "today" or a
// deadline. The line changes each minute, so a turn puts it at the end of its
// input: the prompt before it stays the same and keeps its prefix cache.
// Exact reads still use the tool `system_time`.
class OfficeTurnTime final {
 public:
  // "Current time: Monday 2026-12-14 15:04 UTC." The office does not set a
  // locale, so the weekday is in English.
  static std::string Line();
  // The line of a given time, for the tests.
  static std::string Line(std::int64_t epoch_ms);
};

}  // namespace naim::office
