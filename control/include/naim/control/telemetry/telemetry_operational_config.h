#pragma once

#include "naim/control/telemetry/telemetry_live_store_types.h"

namespace naim::controller {

class TelemetryOperationalConfig final {
 public:
  TelemetryRetentionConfig NormalizeRetention(
      TelemetryRetentionConfig retention) const;
};

}  // namespace naim::controller
