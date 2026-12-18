#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/telemetry/telemetry_persistence_schema.h"
#include "naim/control/telemetry/telemetry_persistence_status_builder.h"
#include "naim/control/telemetry/telemetry_state_types.h"
#include "naim/runtime/runtime_status.h"

namespace naim::controller {

class TelemetryPersistenceRepository final {
 public:
  using FrameConsumer = std::function<void(naim::HostTelemetryFrame)>;

  void Configure(
      TelemetryPersistenceState& state,
      const std::string& db_path,
      std::size_t retention_capacity,
      std::size_t hot_history_capacity,
      const FrameConsumer& consume_frame) const;
  void PersistFrame(
      TelemetryPersistenceState& state,
      const naim::HostTelemetryFrame& frame) const;
  std::size_t LoadRecentFramesPerNode(
      const std::string& db_path,
      std::size_t hot_history_capacity,
      const FrameConsumer& consume_frame) const;
  nlohmann::json BuildStatus(const TelemetryPersistenceState& state) const;

 private:
  std::int64_t SafeSequenceForSqlite(std::uint64_t sequence) const;
  TelemetryPersistenceSchema schema_;
  TelemetryPersistenceStatusBuilder status_builder_;
};

}  // namespace naim::controller
