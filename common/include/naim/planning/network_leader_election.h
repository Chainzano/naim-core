#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/planning/node_selection.h"

namespace naim {

// The outcome of a network leader election: WHO leads the controller
// network right now. Deterministic — computed from the states alone, so
// every node that computes the same snapshot chooses the same leader
// (this is what makes the ~90% convergence property possible without any
// coordination protocol).
//
//   - leader: the elected leader's node name; nullopt when no controller
//     is eligible (the network has no leader — callers decide what to do:
//     wait, vote, re-elect on the next snapshot).
//   - scope: kGlobal — the election is a global policy over the network,
//     never a local/host-scoped one.
//   - candidates: the full ranked candidate list (eligible first in rank
//     order, then excluded), byte-identical to the reference policy's
//     ordering — ready for observability (task 12) without extra plumbing.
//
// The result deliberately carries NO self-check: the caller compares
// `leader` against its own controller name to learn whether IT is the
// leader. Self-election is normal and expected — a node whose snapshot
// ranks itself first becomes the leader.
struct LeaderElectionResult {
  std::optional<std::string> leader;
  std::string reason;
  NodeSelectionOutcome outcome = NodeSelectionOutcome::kNoEligibleNode;
  NodeSelectionScope scope = NodeSelectionScope::kGlobal;
  std::vector<NodeSelectionCandidate> candidates;
};

// Deterministic network leader election — the pure selection algorithm of
// the network snapshot. A pure function of the states (the caller builds
// the snapshot via INetworkSnapshotSource / NetworkSnapshot and passes the
// states here): no IO, no clock, no snapshot capture, no self-check.
//
// The same snapshot always elects the same leader on every controller:
//   - eligible = fresh (not stale) and reachable (availability kAvailable or
//     kOverloaded). An overloaded (high-CPU) controller is NOT excluded — it
//     is only deprioritized by its load in the ranking below. Stale,
//     draining, unavailable and unknown controllers are never eligible.
//   - eligible controllers are ranked by a total order:
//       1. most direct connections first (the best-connected / best-informed
//          node makes the best routing hub — it sees the most of the network),
//       2. fewest GPUs (a CPU-only node is preferred — it is not busy with
//          rendering/training work),
//       3. least dominant load (max of cpu/gpu/disk),
//       4. node name (deterministic tie-break).
//   No self-preference ever sneaks in — the local controller is just another
//   node in the view. When no controller is eligible the result carries no
//   leader.
LeaderElectionResult ElectNetworkLeader(
    const std::vector<NodeState>& states);

}  // namespace naim
