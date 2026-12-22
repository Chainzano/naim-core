#include "naim/control/planning/gossip_network_snapshot_source.h"

#include <utility>

#include "naim/control/planning/controller_self_state.h"

namespace naim::controller {

GossipNetworkSnapshotSource::GossipNetworkSnapshotSource(
    naim::ControllerStore& store, const std::string& controller_name,
    GossipService& gossip, naim::NodeSelectionPolicyConfig policy,
    naim::NodeLoadRegistry* peer_loads)
    : store_(store),
      controller_name_(controller_name),
      gossip_(gossip),
      policy_(std::move(policy)),
      peer_loads_(peer_loads) {}

std::vector<naim::NodeState> GossipNetworkSnapshotSource::CurrentNodeStates(
    std::int64_t now_ms) const {
  // Self from local telemetry (the fresher local truth, overriding any
  // gossiped echo of self); peers from the gossiped view.
  const naim::NodeState self = BuildLocalControllerSelfState(
      store_, controller_name_, now_ms, policy_.max_snapshot_age_ms,
      policy_.overload_threshold);
  const naim::GossipView view = gossip_.View();
  std::vector<naim::NodeState> states =
      naim::GossipViewToNodeStates(view, self, now_ms,
                                   policy_.max_snapshot_age_ms,
                                   policy_.overload_threshold);
  // The validated per-controller reports from the delegation capabilities
  // exchange: when a peer's registry entry is fresh and NEWER than its
  // gossiped self-report, it wins — the validated report replaces a possibly
  // stale placeholder, so the exchange data reaches the election and the
  // delegation-target selection.
  if (peer_loads_ != nullptr) {
    const naim::NodeFreshnessPolicy freshness{policy_.max_snapshot_age_ms};
    for (auto& state : states) {
      if (state.controller_name.empty() ||
          state.controller_name == self.load.node_name) {
        continue;
      }
      const auto reported =
          peer_loads_->Snapshot(state.controller_name, now_ms, freshness);
      if (!reported.has_value() || reported->stale ||
          reported->observed_at_ms <= state.load.observed_at_ms) {
        continue;
      }
      state.load = *reported;
      state.load.node_name = state.controller_name;
      state.availability =
          naim::IsNodeOverloaded(state.load, policy_.overload_threshold)
              ? naim::NodeSelectionAvailability::kOverloaded
              : naim::NodeSelectionAvailability::kAvailable;
    }
  }
  return states;
}

}  // namespace naim::controller
