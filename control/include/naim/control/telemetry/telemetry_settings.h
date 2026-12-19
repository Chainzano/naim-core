#pragma once

#include "naim/control/telemetry/telemetry_live_store_types.h"

namespace naim::controller {

struct TelemetrySettings {
  TelemetryRetentionConfig retention;
  TelemetryAlertThresholds thresholds;
};

}  // namespace naim::controller
