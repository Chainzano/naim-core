#pragma once

#include <cstdint>

namespace naim {

// The number of rows that the state database keeps. Less than the minimum
// becomes the minimum.
struct RetentionSettings {
  static constexpr std::int64_t kMinimumProxyAssignments = 100;
  static constexpr std::int64_t kMinimumEvents = 1000;

  std::int64_t proxy_assignments = 10000;
  std::int64_t events = 250000;
};

}  // namespace naim
