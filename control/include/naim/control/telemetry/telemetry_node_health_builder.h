#pragma once

#include <cstdint>

#include <nlohmann/json.hpp>

#include "naim/control/telemetry/telemetry_frame_health_policy.h"
#include "naim/control/telemetry/telemetry_state_types.h"
#include "naim/runtime/runtime_status.h"

namespace naim::controller {

class TelemetryNodeHealthBuilder final {
 public:
  nlohmann::json Build(
      const naim::HostTelemetryFrame& frame,
      const TelemetryNodeBuffer& buffer,
      std::uint64_t now_ms,
      std::uint64_t controller_ingest_delay_ms) const;

 private:
  TelemetryFrameHealthPolicy health_policy_;
};

}  // namespace naim::controller
