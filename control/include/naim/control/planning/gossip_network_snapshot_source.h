#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "naim/planning/network_snapshot.h"
#include "naim/planning/node_freshness.h"
#include "naim/planning/node_selection_config.h"
#include "naim/state/sqlite_store.h"
#include "naim/control/planning/gossip_service.h"

namespace naim::controller {

// INetworkSnapshotSource whose universe is the GOSSIPED list of controllers
// (not the host-local peer links). Self comes from local telemetry, built by
// BuildLocalControllerSelfState; every other controller in the gossiped view
// carries its self-reported load, freshness-classified at now_ms and
// availability-derived from the dominant load.
//
// This is the source the network leader election (ElectNetworkLeader) runs on:
// once gossip converges, every controller sees the same universe and therefore
// elects the same leader (the caller compares the winner against its own
// controller name).
class GossipNetworkSnapshotSource final : public naim::INetworkSnapshotSource {
 public:
  GossipNetworkSnapshotSource(
      naim::ControllerStore& store, const std::string& controller_name,
      GossipService& gossip,
      naim::NodeSelectionPolicyConfig policy = naim::NodeSelectionPolicyConfig{},
      naim::NodeLoadRegistry* peer_loads = nullptr);

  std::vector<naim::NodeState> CurrentNodeStates(std::int64_t now_ms) const override;

 private:
  naim::ControllerStore& store_;
  std::string controller_name_;
  GossipService& gossip_;
  naim::NodeSelectionPolicyConfig policy_;
  // Optional registry of the VALIDATED per-controller load reports received
  // over the delegation capabilities exchange. A fresh report newer than the
  // peer's gossiped self-report wins: it passed the validation gate, so the
  // peer carries its validated load instead of a stale placeholder.
  naim::NodeLoadRegistry* peer_loads_{nullptr};
};

}  // namespace naim::controller
