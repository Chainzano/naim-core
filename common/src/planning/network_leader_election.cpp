#include "naim/planning/network_leader_election.h"

#include <algorithm>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace naim {

namespace {

// The exclusion reason for a node in the leader election. kNone (eligible)
// when the node is fresh and reachable (kAvailable or kOverloaded); an
// overloaded node is eligible (only deprioritized by its load in the ranking).
// Otherwise the most actionable reason: stale, draining, unavailable, unknown.
NodeExclusionReason ClassifyLeaderExclusion(const NodeState& state) {
  if (state.load.stale) {
    return NodeExclusionReason::kStale;
  }
  switch (state.availability) {
    case NodeSelectionAvailability::kAvailable:
    case NodeSelectionAvailability::kOverloaded:
      return NodeExclusionReason::kNone;
    case NodeSelectionAvailability::kDraining:
      return NodeExclusionReason::kDraining;
    case NodeSelectionAvailability::kUnavailable:
      return NodeExclusionReason::kUnavailable;
    case NodeSelectionAvailability::kUnknown:
    default:
      return NodeExclusionReason::kUnknownAvailability;
  }
}

// Presentation order of excluded reasons (most actionable first).
int ExclusionPriority(NodeExclusionReason reason) {
  switch (reason) {
    case NodeExclusionReason::kStale:
      return 0;
    case NodeExclusionReason::kDraining:
      return 1;
    case NodeExclusionReason::kUnavailable:
      return 2;
    case NodeExclusionReason::kUnknownAvailability:
      return 3;
    default:
      return 4;
  }
}

// Total, deterministic leader order:
//   1. most direct connections (the best-connected / best-informed node is the
//      best routing hub),
//   2. fewest GPUs (a CPU-only node is preferred),
//   3. least dominant load (a heavily loaded CPU is deprioritized),
//   4. node name (deterministic tie-break).
bool LeaderBeats(const NodeState* a, const NodeState* b) {
  if (a->direct_connections != b->direct_connections) {
    return a->direct_connections > b->direct_connections;
  }
  if (a->gpu_count != b->gpu_count) {
    return a->gpu_count < b->gpu_count;
  }
  const double load_a = DominantLoad(a->load);
  const double load_b = DominantLoad(b->load);
  if (load_a != load_b) {
    return load_a < load_b;
  }
  return a->load.node_name < b->load.node_name;
}

// A short "N label, ..." summary of the excluded reasons, in stable order.
std::string SummarizeExcluded(const std::vector<NodeExclusionReason>& reasons) {
  const NodeExclusionReason keys[] = {
      NodeExclusionReason::kStale,
      NodeExclusionReason::kDraining,
      NodeExclusionReason::kUnavailable,
      NodeExclusionReason::kUnknownAvailability,
  };
  const char* labels[] = {"stale", "draining", "unavailable",
                          "unknown-availability"};
  std::string summary;
  for (std::size_t i = 0; i < 4; ++i) {
    int count = 0;
    for (const NodeExclusionReason reason : reasons) {
      if (reason == keys[i]) {
        ++count;
      }
    }
    if (count <= 0) {
      continue;
    }
    if (!summary.empty()) {
      summary += ", ";
    }
    summary += std::to_string(count) + " " + labels[i];
  }
  return summary;
}

}  // namespace

LeaderElectionResult ElectNetworkLeader(
    const std::vector<NodeState>& states) {
  // The leader election is a pure, deterministic function of the (converged)
  // network snapshot: it ranks the fresh, reachable controllers by direct
  // connection count, then GPU profile, then load, then name. It carries no
  // self-preference — the local controller is just another node in the view,
  // so a converged network elects the same leader on every controller.
  LeaderElectionResult result;
  result.scope = NodeSelectionScope::kGlobal;

  // Deduplicate by node name (first occurrence wins); skip empty names.
  std::vector<const NodeState*> nodes;
  std::unordered_set<std::string> seen;
  for (const NodeState& state : states) {
    const std::string& name = state.load.node_name;
    if (name.empty() || !seen.insert(name).second) {
      continue;
    }
    nodes.push_back(&state);
  }

  // Classify every node (eligible kNone or excluded with a reason) and carry
  // its pre-ranked fields, the same shape the reference selector exposes.
  struct Entry {
    const NodeState* state;
    NodeSelectionCandidate candidate;
  };
  std::vector<Entry> entries;
  entries.reserve(nodes.size());
  for (const NodeState* node : nodes) {
    Entry entry;
    entry.state = node;
    entry.candidate.node_name = node->load.node_name;
    entry.candidate.controller_name = node->controller_name;
    entry.candidate.dominant_load = DominantLoad(node->load);
    entry.candidate.exclusion_reason = ClassifyLeaderExclusion(*node);
    entries.push_back(std::move(entry));
  }

  std::vector<Entry*> eligible;
  std::vector<Entry*> excluded;
  for (auto& entry : entries) {
    if (entry.candidate.exclusion_reason == NodeExclusionReason::kNone) {
      eligible.push_back(&entry);
    } else {
      excluded.push_back(&entry);
    }
  }
  std::sort(eligible.begin(), eligible.end(),
            [](const Entry* a, const Entry* b) {
              return LeaderBeats(a->state, b->state);
            });
  // Excluded nodes: most actionable reason first, then name (deterministic).
  std::sort(excluded.begin(), excluded.end(),
            [](const Entry* a, const Entry* b) {
              const int pa = ExclusionPriority(a->candidate.exclusion_reason);
              const int pb = ExclusionPriority(b->candidate.exclusion_reason);
              if (pa != pb) {
                return pa < pb;
              }
              return a->candidate.node_name < b->candidate.node_name;
            });

  // Candidates: eligible first in rank order, then excluded (rank 0, with a
  // reason); every unique node appears exactly once.
  int rank = 1;
  for (Entry* entry : eligible) {
    entry->candidate.rank = rank++;
    result.candidates.push_back(entry->candidate);
  }
  for (Entry* entry : excluded) {
    entry->candidate.rank = 0;
    result.candidates.push_back(entry->candidate);
  }

  if (eligible.empty()) {
    result.outcome = NodeSelectionOutcome::kNoEligibleNode;
    if (entries.empty()) {
      result.reason = "no node states provided";
    } else {
      std::vector<NodeExclusionReason> reasons;
      reasons.reserve(excluded.size());
      for (Entry* entry : excluded) {
        reasons.push_back(entry->candidate.exclusion_reason);
      }
      result.reason = "no eligible node: " + SummarizeExcluded(reasons);
    }
    return result;
  }

  const Entry* leader = eligible.front();
  result.outcome = NodeSelectionOutcome::kSelected;
  result.leader = leader->state->load.node_name;
  std::ostringstream reason;
  reason << "elected '" << leader->state->load.node_name
         << "' - most connected (" << leader->state->direct_connections
         << " direct links), gpu_count " << leader->state->gpu_count
         << ", dominant load " << DominantLoad(leader->state->load);
  result.reason = reason.str();
  return result;
}

}  // namespace naim
