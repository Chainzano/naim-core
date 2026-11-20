#include "naim/planning/node_load.h"

#include <algorithm>
#include <cmath>

#include "naim/runtime/runtime_status.h"

namespace naim {

namespace {

// Canonical sanitization: non-finite or out-of-range values become 0
// ("no data"). Every consumer of load values must pass through here.
double SanitizeLoad(double value) {
  if (!std::isfinite(value))
    return 0.0;
  return std::clamp(value, 0.0, 1.0);
}

}  // namespace

NodeLoadSnapshot ToNodeLoadSnapshot(const HostTotalTelemetryFrame& frame,
                                    const std::string& node_name,
                                    std::int64_t observed_at_ms) {
  NodeLoadSnapshot snapshot;
  snapshot.node_name = node_name;
  snapshot.cpu = SanitizeLoad(frame.cpu);
  snapshot.gpu = SanitizeLoad(frame.gpu);
  snapshot.disk = SanitizeLoad(frame.disk);
  snapshot.min = SanitizeLoad(frame.min);
  snapshot.max = SanitizeLoad(frame.max);
  snapshot.observed_at_ms = observed_at_ms;
  return snapshot;
}

NodeLoadSnapshot NodeLoadSnapshotFromStatusJson(
    const std::string& node_name,
    const std::string& status_json,
    std::int64_t observed_at_ms) {
  NodeLoadSnapshot snapshot;
  snapshot.node_name = node_name;
  snapshot.observed_at_ms = observed_at_ms;
  try {
    const auto frame = DeserializeHostTotalStatusJson(status_json);
    snapshot.cpu = SanitizeLoad(frame.cpu);
    snapshot.gpu = SanitizeLoad(frame.gpu);
    snapshot.disk = SanitizeLoad(frame.disk);
    snapshot.min = SanitizeLoad(frame.min);
    snapshot.max = SanitizeLoad(frame.max);
  } catch (const std::exception&) {
    // Malformed payload: zeroed snapshot (no data), never an exception.
  }
  return snapshot;
}

double DominantLoad(const NodeLoadSnapshot& snapshot) {
  return std::max({snapshot.cpu, snapshot.gpu, snapshot.disk});
}

}  // namespace naim
