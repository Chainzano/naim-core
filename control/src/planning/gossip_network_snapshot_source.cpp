#include "naim/control/planning/gossip_network_snapshot_source.h"

#include <utility>

#include "naim/control/planning/controller_self_state.h"

namespace naim::controller {

GossipNetworkSnapshotSource::GossipNetworkSnapshotSource(
    naim::ControllerStore& store, const std::string& controller_name,
    GossipService& gossip, naim::NodeSelectionPolicyConfig policy)
    : store_(store),
      controller_name_(controller_name),
      gossip_(gossip),
      policy_(std::move(policy)) {}

std::vector<naim::NodeState> GossipNetworkSnapshotSource::CurrentNodeStates(
    std::int64_t now_ms) const {
  // Self from local telemetry (the fresher local truth, overriding any
  // gossiped echo of self); peers from the gossiped view.
  const naim::NodeState self = BuildLocalControllerSelfState(
      store_, controller_name_, now_ms, policy_.max_snapshot_age_ms,
      policy_.overload_threshold);
  const naim::GossipView view = gossip_.View();
  return naim::GossipViewToNodeStates(view, self, now_ms,
                                      policy_.max_snapshot_age_ms,
                                      policy_.overload_threshold);
}

}  // namespace naim::controller
