#pragma once

#include <nlohmann/json.hpp>

namespace naim::controller {

// The levels from which a node has an alarm. Clients get them in the
// dashboard and have no levels of their own.
class AlarmLevels final {
 public:
  static constexpr int kTemperatureC = 85;
  static constexpr double kMemoryFraction = 0.9;

  static nlohmann::json ToJson() {
    return {{"temperature_c", kTemperatureC}, {"memory_fraction", kMemoryFraction}};
  }
};

}  // namespace naim::controller
