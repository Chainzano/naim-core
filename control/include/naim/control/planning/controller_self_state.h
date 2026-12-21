#pragma once

#include <cstdint>
#include <string>

#include "naim/planning/node_selection.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The local controller's own NodeState, built from its fleet telemetry: one
// frame per host observation, aggregated into a single cpu/gpu/disk snapshot,
// stamped with the freshest parseable heartbeat, freshness-classified at
// now_ms by max_age_ms, and availability derived from the dominant load vs
// overload_threshold (kOverloaded or kAvailable: the controller is alive and
// is producing this state). Reads only the controller store; now_ms is a
// parameter (never a clock read). Shared by the gossip snapshot source and the
// live GossipService self-load: the self-state rule has one implementation.
naim::NodeState BuildLocalControllerSelfState(
    naim::ControllerStore& store, const std::string& controller_name,
    std::int64_t now_ms, std::int64_t max_age_ms, double overload_threshold);

}  // namespace naim::controller
