#pragma once

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "naim/planning/node_load.h"
#include "naim/planning/node_selection.h"

namespace naim {

// Protocol version of the controller-network gossip view exchange. The
// payload is a self-contained full view (see SerializeGossipView /
// ParseGossipView); a payload with a different contract_version is rejected
// whole (ParseGossipView returns nullopt) and the sender falls back to its
// previous view — an old peer simply keeps whatever it already knows.
inline constexpr int kControllerGossipProtocolVersion = 1;

// One controller's self-reported state, spread through the controller
// network by gossip. This is the L2 (controller) membership unit: a
// controller is an identity (node_name), an endpoint (controller_url) that
// lets peers reach it, its own aggregate fleet load (NodeLoadSnapshot) and a
// Lamport-style merge key (version).
//
// The load is the controller's OWN aggregate (built from its own hosts), so
// observed_at_ms is on the SELF's clock — consumers must freshness-classify
// it (ClassifySnapshot) against their own clock before trusting it, exactly
// like the peer-load exchange. A controller that dies stops advancing its
// own load, so its observed_at_ms freezes and ages out to stale — that is
// the failure detection (no ping/indirect-ping; the frozen timestamp is the
// signal).
struct GossipControllerState {
  // The controller's routing identity (globally unique across the network).
  std::string node_name;
  // How a peer reaches this controller (its HTTP endpoint base).
  std::string controller_url;
  // The controller's own aggregate fleet load (load.node_name == node_name).
  NodeLoadSnapshot load;
  // Lamport-style merge key; higher wins. Managed by the gossip service.
  std::uint64_t version = 0;
  // Total GPU devices in this controller's fleet (0 = a pure CPU node).
  // Self-reported; the leader election prefers CPU-only nodes.
  int gpu_count = 0;
  // How many controllers this controller can reach directly (its reachable
  // view size, excluding itself). Self-reported; the leader election ranks
  // the most-connected controller first.
  int direct_connections = 0;
  // Fleet machine capacity self-report (registered hosts and idle ones);
  // -1 = not reported (older peers). Delegation skips controllers that
  // report zero idle machines.
  int machine_count = -1;
  int idle_machine_count = -1;
  // Additive capability fields (absent in older payloads = not reported):
  // the delegation target selection matches a task's platform/model/memory
  // requirements against them.
  std::string platform;
  std::string model;
  std::int64_t memory_bytes = 0;
};

// Structural equality (identity + endpoint + merge key + load aggregate +
// topology/capability). `stale` is excluded: it is derived by the freshness
// policy, not part of the gossiped state.
inline bool operator==(const GossipControllerState& a,
                       const GossipControllerState& b) {
  return a.node_name == b.node_name &&
         a.controller_url == b.controller_url && a.version == b.version &&
         a.gpu_count == b.gpu_count &&
         a.direct_connections == b.direct_connections &&
         a.load.node_name == b.load.node_name && a.load.cpu == b.load.cpu &&
         a.load.gpu == b.load.gpu && a.load.disk == b.load.disk &&
         a.load.min == b.load.min && a.load.max == b.load.max &&
         a.load.observed_at_ms == b.load.observed_at_ms &&
         a.platform == b.platform && a.model == b.model &&
         a.memory_bytes == b.memory_bytes;
}

// The full set of controllers a node currently knows about (its "view"),
// keyed by node name. A std::map, so iteration (and every derived list) is
// deterministic (name-sorted). An empty view means "nothing known yet"
// (pre-bootstrap); it is never treated as a healthy empty network.
using GossipView = std::map<std::string, GossipControllerState>;

// Outcome of a pure view merge.
struct GossipMergeResult {
  // The merged view (the union of both inputs, one winner per node name).
  GossipView view;
  // The highest version present in the merged view, so a Lamport clock can
  // advance to at least it (its future self-updates then outrank any state
  // it has seen).
  std::uint64_t max_version = 0;
};

// Pure, deterministic, commutative + associative + idempotent merge (a
// semilattice join) of two views. For every node name in the union, the
// state with the higher version wins; equal versions break by the higher
// observed_at_ms (the newer self-report); identical versions AND timestamps
// break by a deterministic total order over the remaining fields, so the
// result never depends on the arrival order. Commutativity (merge(a,b)==
// merge(b,a)) is what makes gossip converge: every controller, exchanging
// views with random peers, reaches the same view in O(log N) rounds.
// No clock, no IO, no exceptions.
GossipMergeResult MergeGossipView(const GossipView& mine, const GossipView& theirs);

// Pure: build the node-states list (the direct input of
// INodeSelector::Select / ElectNetworkLeader) from a gossiped view.
//   - `self` (the local controller's fresh state, built from local
//     telemetry) is always first and OVERRIDES whatever the view says about
//     the local controller (a gossiped echo of self is never fresher than
//     the local truth); the matching view entry is skipped. The self's
//     direct_connections is computed from the view (how many controllers the
//     local controller can reach directly); its gpu_count is taken from the
//     fresh local state.
//   - every other controller in the view becomes a NodeState whose load is
//     the gossiped self-report, freshness-classified (stale) at now_ms by
//     max_age_ms, and availability derived from the dominant load vs
//     overload_threshold — exactly the local/peer rule. A gossiped load that
//     cannot be freshness-classified (observed_at_ms <= 0) is stale with
//     kUnknown availability — never "free". gpu_count and direct_connections
//     are copied from the gossiped entry (the peer's own self-report).
//   - the list is deterministic: self first, then peers in name-sorted
//     (view) order.
std::vector<NodeState> GossipViewToNodeStates(const GossipView& view,
                                              const NodeState& self,
                                              std::int64_t now_ms,
                                              std::int64_t max_age_ms,
                                              double overload_threshold);

// How many controllers in `view` the controller named `self_name` can reach
// directly: the count of OTHER entries carrying a non-empty controller_url
// (a reachable endpoint). This is a controller's "direct connection count" —
// its vantage point over the network — used by the leader election to prefer
// the most-connected controller. Pure and deterministic.
int CountDirectConnections(const GossipView& view, const std::string& self_name);

// Wire codec for the view exchange (nlohmann::json). Total on its input:
// Serialize never throws; Parse returns std::nullopt for malformed or
// non-object input instead of throwing. The payload is the full view, so
// one message carries everything a peer needs to merge. Gossiped load is
// UNTRUSTED DATA: Parse normalizes each load (finite, clamped to [0,1],
// min/max re-derived) and drops entries with an empty node_name, so a
// misbehaving or buggy peer can never crash a consumer or poison the view.
nlohmann::json SerializeGossipView(const GossipView& view);
std::optional<GossipView> ParseGossipView(const nlohmann::json& json);

// Parse an operator-provided bootstrap seed list (comma-separated "name=url"
// pairs) into the initial gossip view. Total on its input: an empty or
// malformed token (no "=", empty name or url, oversized) is skipped; it never
// throws. Each seed entry carries the operator-known identity + endpoint and a
// ZERO placeholder load (version 0, observed_at_ms 0): it is only a pointer to
// reach the controller, and the controller's first self-report (version >= 1)
// replaces the placeholder through the normal merge. The seed name should match
// the controller's own identity (NAIM_CONTROLLER_NAME) so the update lands on
// the same view entry.
GossipView ParseGossipSeed(const std::string& raw);

// Default (no-op) bootstrap view: EMPTY. Used when the operator supplies no
// seed (NAIM_CONTROLLER_GOSIP_SEEDS unset). The operator-configured seed is
// parsed via ParseGossipSeed and passed to the GossipService instead; this
// remains the empty fallback so a controller with no seed starts knowing only
// itself and learns the network when a peer contacts it.
const GossipView& SeedGossipView();

}  // namespace naim
