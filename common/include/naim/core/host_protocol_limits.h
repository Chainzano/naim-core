#pragma once

namespace naim::host_protocol_limits {

inline constexpr int kAssignmentLongPollMaximumMs = 30000;
inline constexpr int kControllerTransportMarginSeconds = 15;
inline constexpr int kControllerTransportDefaultTimeoutSeconds =
    (kAssignmentLongPollMaximumMs / 1000) + kControllerTransportMarginSeconds;

static_assert(kAssignmentLongPollMaximumMs % 1000 == 0);
static_assert(kControllerTransportDefaultTimeoutSeconds * 1000 >
              kAssignmentLongPollMaximumMs);

} // namespace naim::host_protocol_limits
