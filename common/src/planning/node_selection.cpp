#include "naim/planning/node_selection.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace naim {
namespace {

// One input node after deduplication, with its pre-ranked fields. The
// pointer stays valid for the duration of Select (the caller's vector is
// not mutated).
struct CandidateRow {
  NodeSelectionCandidate candidate;
  const NodeState* state = nullptr;
};

// Total order used everywhere: dominant load, then min load, then name.
bool OrderCandidates(const CandidateRow& a, const CandidateRow& b) {
  if (a.candidate.dominant_load != b.candidate.dominant_load) {
    return a.candidate.dominant_load < b.candidate.dominant_load;
  }
  if (a.state->load.min != b.state->load.min) {
    return a.state->load.min < b.state->load.min;
  }
  return a.candidate.node_name < b.candidate.node_name;
}

std::string FormatValue(double value) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%g", value);
  return buffer;
}

std::string DescribeLoad(const NodeLoadSnapshot& load) {
  return "cpu " + FormatValue(load.cpu) + ", gpu " + FormatValue(load.gpu) +
         ", disk " + FormatValue(load.disk) + ", min " + FormatValue(load.min) +
         ", max " + FormatValue(load.max);
}

// Exclusion priority: explicit > stale > draining > unavailable > unknown.
NodeExclusionReason ClassifyState(
    const NodeState& state, const std::unordered_set<std::string>& excluded) {
  const std::string& name = state.load.node_name;
  if (excluded.count(name) != 0) {
    return NodeExclusionReason::kExplicitlyExcluded;
  }
  if (state.load.stale) {
    return NodeExclusionReason::kStale;
  }
  switch (state.availability) {
    case NodeSelectionAvailability::kAvailable:
      return NodeExclusionReason::kNone;
    case NodeSelectionAvailability::kOverloaded:
      return NodeExclusionReason::kOverloaded;
    case NodeSelectionAvailability::kDraining:
      return NodeExclusionReason::kDraining;
    case NodeSelectionAvailability::kUnavailable:
      return NodeExclusionReason::kUnavailable;
    case NodeSelectionAvailability::kUnknown:
    default:
      break;
  }
  return NodeExclusionReason::kUnknownAvailability;
}

// Deterministic "N reason, ..." summary of the excluded nodes, in stable
// reason order.
std::string SummarizeExclusions(const std::vector<CandidateRow>& rows) {
  const NodeExclusionReason order[] = {
      NodeExclusionReason::kStale,
      NodeExclusionReason::kOverloaded,
      NodeExclusionReason::kDraining,
      NodeExclusionReason::kUnavailable,
      NodeExclusionReason::kUnknownAvailability,
      NodeExclusionReason::kPinnedToOtherNode,
      NodeExclusionReason::kExplicitlyExcluded,
  };
  std::string summary;
  for (const NodeExclusionReason reason : order) {
    int count = 0;
    for (const CandidateRow& row : rows) {
      if (row.candidate.exclusion_reason == reason) {
        ++count;
      }
    }
    if (count <= 0) {
      continue;
    }
    if (!summary.empty()) {
      summary += ", ";
    }
    summary += std::to_string(count) + " " + NodeExclusionReasonToString(reason);
  }
  return summary;
}

}  // namespace

const char* NodeSelectionAvailabilityToString(
    NodeSelectionAvailability availability) {
  switch (availability) {
    case NodeSelectionAvailability::kAvailable:
      return "available";
    case NodeSelectionAvailability::kDraining:
      return "draining";
    case NodeSelectionAvailability::kUnavailable:
      return "unavailable";
    case NodeSelectionAvailability::kOverloaded:
      return "overloaded";
    case NodeSelectionAvailability::kUnknown:
    default:
      return "unknown";
  }
}

const char* NodeExclusionReasonToString(NodeExclusionReason reason) {
  switch (reason) {
    case NodeExclusionReason::kNone:
      return "eligible";
    case NodeExclusionReason::kStale:
      return "stale";
    case NodeExclusionReason::kOverloaded:
      return "overloaded";
    case NodeExclusionReason::kDraining:
      return "draining";
    case NodeExclusionReason::kUnavailable:
      return "unavailable";
    case NodeExclusionReason::kUnknownAvailability:
      return "unknown-availability";
    case NodeExclusionReason::kPinnedToOtherNode:
      return "pinned-to-other-node";
    case NodeExclusionReason::kExplicitlyExcluded:
      return "explicitly-excluded";
  }
  return "eligible";
}

NodeSelectionResult LeastLoadedNodeSelector::Select(
    const NodeSelectionRequest& request,
    const std::vector<NodeState>& states) const {
  NodeSelectionResult result;
  const bool has_pin = request.pinned_node_name.has_value() &&
                       !request.pinned_node_name->empty();

  const std::unordered_set<std::string> excluded(
      request.excluded_node_names.begin(), request.excluded_node_names.end());

  // Deduplicate by node name (first occurrence wins); skip empty names.
  std::vector<CandidateRow> rows;
  std::unordered_set<std::string> seen;
  bool pin_present = false;
  for (const NodeState& state : states) {
    const std::string& name = state.load.node_name;
    if (name.empty() || !seen.insert(name).second) {
      continue;
    }
    if (has_pin && name == *request.pinned_node_name) {
      pin_present = true;
    }
    CandidateRow row;
    row.state = &state;
    row.candidate.node_name = name;
    row.candidate.controller_name = state.controller_name;
    row.candidate.dominant_load = DominantLoad(state.load);
    row.candidate.exclusion_reason = ClassifyState(state, excluded);
    if (has_pin && name != *request.pinned_node_name &&
        row.candidate.exclusion_reason == NodeExclusionReason::kNone) {
      row.candidate.exclusion_reason = NodeExclusionReason::kPinnedToOtherNode;
    }
    rows.push_back(std::move(row));
  }

  std::sort(rows.begin(), rows.end(), OrderCandidates);

  int next_rank = 1;
  for (CandidateRow& row : rows) {
    if (row.candidate.exclusion_reason == NodeExclusionReason::kNone) {
      row.candidate.rank = next_rank++;
    }
  }

  const CandidateRow* selected = nullptr;
  for (const CandidateRow& row : rows) {
    if (row.candidate.rank == 1) {
      selected = &row;
      break;
    }
  }

  if (has_pin && !pin_present) {
    result.outcome = NodeSelectionOutcome::kInvalidRequest;
    result.reason = "pinned node '" + *request.pinned_node_name +
                    "' is not present in the provided states";
  } else if (selected != nullptr) {
    result.outcome = NodeSelectionOutcome::kSelected;
    result.selected_node = selected->candidate.node_name;
    result.reason = "selected '" + selected->candidate.node_name +
                    "' - least eligible, dominant load " +
                    FormatValue(selected->candidate.dominant_load) + " (" +
                    DescribeLoad(selected->state->load) + ")";
    if (has_pin) {
      result.reason += " (pinned)";
    }
  } else if (rows.empty()) {
    result.outcome = NodeSelectionOutcome::kNoEligibleNode;
    result.reason = "no node states provided";
  } else if (has_pin) {
    result.outcome = NodeSelectionOutcome::kNoEligibleNode;
    NodeExclusionReason pinned_reason = NodeExclusionReason::kUnknownAvailability;
    for (const CandidateRow& row : rows) {
      if (row.candidate.node_name == *request.pinned_node_name) {
        pinned_reason = row.candidate.exclusion_reason;
        break;
      }
    }
    result.reason = "pinned node '" + *request.pinned_node_name +
                    "' is not eligible: " +
                    NodeExclusionReasonToString(pinned_reason);
  } else {
    result.outcome = NodeSelectionOutcome::kNoEligibleNode;
    result.reason = "no eligible node: " + SummarizeExclusions(rows);
  }

  // Candidates: eligible first in rank order, then excluded in the same
  // deterministic order; every unique input node appears exactly once.
  std::vector<NodeSelectionCandidate> ranked;
  std::vector<NodeSelectionCandidate> rejected;
  for (const CandidateRow& row : rows) {
    if (row.candidate.rank > 0) {
      ranked.push_back(row.candidate);
    } else {
      rejected.push_back(row.candidate);
    }
  }
  result.candidates = std::move(ranked);
  for (const NodeSelectionCandidate& candidate : rejected) {
    result.candidates.push_back(candidate);
  }
  return result;
}

}  // namespace naim
