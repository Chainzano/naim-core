#include "naim/runtime/office/office_turn_time.h"

#include "naim/core/platform_compat.h"

#include <chrono>
#include <ctime>

namespace naim::office {

std::string OfficeTurnTime::Line() {
  return Line(std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count());
}

std::string OfficeTurnTime::Line(std::int64_t epoch_ms) {
  const auto seconds = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm utc{};
  if (!naim::platform::GmTime(&seconds, &utc)) {
    return "Current time: unknown.";
  }
  char text[48];
  const auto size = std::strftime(text, sizeof(text), "%A %Y-%m-%d %H:%M", &utc);
  return "Current time: " + std::string(text, size) + " UTC.";
}

}  // namespace naim::office
