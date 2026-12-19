#include "naim/control/telemetry/telemetry_operational_config.h"

#include <algorithm>

namespace naim::controller {

TelemetryRetentionConfig TelemetryOperationalConfig::NormalizeRetention(
    TelemetryRetentionConfig retention) const {
  retention.hot_history_capacity =
      std::max<std::size_t>(1, retention.hot_history_capacity);
  retention.stream_batch_limit =
      std::max<std::size_t>(1, retention.stream_batch_limit);
  retention.durable_history_capacity =
      std::max<std::size_t>(1, retention.durable_history_capacity);
  retention.warm_bucket_ms = std::max<std::uint64_t>(1, retention.warm_bucket_ms);
  retention.cold_bucket_ms =
      std::max<std::uint64_t>(retention.warm_bucket_ms, retention.cold_bucket_ms);
  return retention;
}

}  // namespace naim::controller
