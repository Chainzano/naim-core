#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "naim/planning/node_load.h"

namespace naim {

// Availability of a node for new work, as seen by a node selector.
//
// Concrete producers map their own models onto these states before calling
// INodeSelector::Select: a single-controller local implementation maps the
// host registry session state / heartbeat plus the scheduler draining
// model; a global (multi-controller) implementation maps the shared
// registry. The contract itself never reads a registry.
enum class NodeSelectionAvailability {
  kUnknown,     // not reported; ineligible for new work
  kAvailable,   // can accept new work
  kDraining,    // must not receive new work (existing work may continue)
  kUnavailable, // down or session lost
  kOverloaded,  // reachable, but at/above the policy's overload threshold
};

const char* NodeSelectionAvailabilityToString(
    NodeSelectionAvailability availability);

// Aggregate, node-level selection state — the only input a selector sees.
//
// Deliberately contains NO per-GPU data: `load` is the normalized
// {cpu,gpu,disk,min,max} aggregate (NodeLoadSnapshot), where `gpu` is the
// node's aggregate GPU utilization, not a per-card view. Freshness
// (`stale`, `observed_at_ms`) is classified by the producer before the
// call, so Select() never reads a clock.
struct NodeState {
  NodeLoadSnapshot load;
  NodeSelectionAvailability availability =
      NodeSelectionAvailability::kUnknown;
  // Which controller owns this node; empty = local/unknown. The global
  // (L2) producer sets it for every node so policies and consumers can tell
  // local from remote (local-first tie-break, routing, observability);
  // local producers may leave it empty. A global producer must keep node
  // identity unambiguous across controllers (globally unique or
  // controller-qualified names), because consumers key on node_name.
  std::string controller_name;
  // Total GPU devices across this controller's fleet (0 = a pure CPU node).
  // Set by the global (L2) producer from gossiped self-state; local producers
  // may leave 0. The leader election prefers CPU-only nodes (fewer GPUs).
  int gpu_count = 0;
  // How many controllers this controller can reach directly (its reachable
  // gossip-view size, excluding itself). Set by the global (L2) producer; the
  // leader election ranks the most-connected controller first — the best
  // vantage point over the network makes the best routing hub.
  int direct_connections = 0;
  // Fleet machine capacity self-report: registered hosts (machines) this
  // controller operates and how many of them are idle (dominant load below
  // the overload threshold). -1 = not reported (older peers): selectors then
  // ignore machine capacity; a reported 0 means "no idle machine" and makes
  // the controller an invalid delegation target.
  int machine_count = -1;
  int idle_machine_count = -1;
  // Hardware platform the controller reports for its fleet (empty = not
  // reported). The delegation target selection matches a task's platform
  // requirement against it: a controller that does not report the required
  // platform is not eligible for that task.
  std::string platform;
  // The model the controller reports (empty = not reported), matched against
  // a task's model requirement the same way.
  std::string model;
  // Total fleet memory in bytes (0 = not reported). A task with a memory
  // floor is only delegated to a controller reporting at least that much.
  std::int64_t memory_bytes = 0;
};

// A node-selection request.
//
// `resource_class` is an abstract resource category (e.g. "gpu-capable
// node", "storage node"); it never names a concrete device — which device
// satisfies the request is decided by the selected node's local logic (see
// the hand-off rule on INodeSelector).
struct NodeSelectionRequest {
  // Abstract resource category; empty means "any node".
  std::string resource_class;
  // When set (and non-empty), only this node may be selected.
  std::optional<std::string> pinned_node_name;
  // Nodes that must never be selected.
  std::vector<std::string> excluded_node_names;
  // Unix millis by which the caller wants the request satisfied; 0 = no
  // deadline. Informational for policies (e.g. how much snapshot staleness
  // to tolerate); the reference policy ignores it.
  std::int64_t deadline_ms = 0;
};

// Why a candidate was not selectable. kNone means the node is eligible.
// When several conditions apply, the most actionable one is reported, in
// this priority order: kExplicitlyExcluded, kStale, kOverloaded, kDraining,
// kUnavailable, kUnknownAvailability, kPinnedToOtherNode.
enum class NodeExclusionReason {
  kNone,
  kStale,                // snapshot stale or not freshness-classifiable
  kOverloaded,           // availability is kOverloaded (over the threshold)
  kDraining,             // availability is kDraining
  kUnavailable,          // availability is kUnavailable
  kUnknownAvailability,  // availability not reported
  kPinnedToOtherNode,    // the request pins a different node
  kExplicitlyExcluded,   // named in the request's excluded list
};

const char* NodeExclusionReasonToString(NodeExclusionReason reason);

// One entry of the ranked candidate list.
struct NodeSelectionCandidate {
  std::string node_name;
  // Origin of the node, copied from the input NodeState (empty = local).
  std::string controller_name;
  NodeExclusionReason exclusion_reason = NodeExclusionReason::kNone;
  // max(cpu, gpu, disk) of the node's snapshot; 0 when it carries no data.
  double dominant_load = 0;
  // 1-based position among eligible nodes; 0 when the node was excluded.
  int rank = 0;
};

enum class NodeSelectionOutcome {
  kSelected,
  kNoEligibleNode,
  kInvalidRequest,  // e.g. a pin to a node not present in the states
};

// Which selection layer made the choice. Local implementations report
// kLocal (the default, including consumers running with L2 disabled); a
// global (L2) policy reports kGlobal when it selects across controllers
// and kGlobalFallbackToLocal when no global node was eligible and it
// returned the local selector's result instead. Consumers use this to
// count fallbacks (task 12) without any extra plumbing.
enum class NodeSelectionScope {
  kLocal,
  kGlobal,
  kGlobalFallbackToLocal,
};

// The outcome of a selection: the selected node, a human-readable reason,
// and the complete ranked candidate list — eligible first in rank order,
// then the excluded nodes in deterministic order, every unique input node
// exactly once. The payload is meant to explain "why was node X chosen /
// rejected" without logs.
struct NodeSelectionResult {
  NodeSelectionOutcome outcome = NodeSelectionOutcome::kNoEligibleNode;
  NodeSelectionScope scope = NodeSelectionScope::kLocal;
  std::optional<std::string> selected_node;
  std::string reason;
  std::vector<NodeSelectionCandidate> candidates;
};

// Abstract node-selection contract.
//
// Select is a pure, deterministic policy: a function only of
// (request, states) — no IO, no clock, no hidden state; the same input
// always yields the same result. Freshness classification (stale) happens
// before the call, so the policy never needs "now".
//
// The contract selects a NODE by aggregate state only. It never sees
// per-GPU data and never decides which GPU a workload runs on.
//
// HAND-OFF RULE (part of the contract): once a node is selected, the
// request is handed to that node and the node's LOCAL logic performs the
// concrete resource (GPU) selection. In the controller the hand-off is the
// existing SelectAutoPlacement run with requested_node_name =
// NodeSelectionResult::selected_node; in hostd it is applying the device
// the node reports. Implementations of INodeSelector therefore stop at the
// node level and must not pick devices.
//
// The producer of `states` is responsible for capability filtering: only
// nodes able to host request.resource_class are included (e.g. role
// execution-mode fit, having any device at all). The policy itself never
// inspects roles, devices, or capabilities.
//
// GOVERNANCE BOUNDARY (part of the contract): the candidate set passed to
// Select is already filtered by the operator's approval/permission model
// (which controllers may send to which, which operations, concurrency
// caps). The selector neither models nor overrides permissions — it only
// orders the approved candidates and never widens the set. A consumer
// re-selecting after a capacity refusal re-invokes Select with the refused
// node added to request.excluded_node_names.
//
// Policy-specific parameters (overload thresholds, local-first preference,
// per-consumer toggles) belong to the policy instance's configuration, not
// to this interface — Select(request, states) stays the single entry point
// for local and global implementations alike.
//
// The contract is implementable both locally (a single controller builds
// NodeState from its own telemetry + registry) and globally (a
// multi-controller setup builds it from the shared registry); in both
// cases the selection must stay a pure function of (request, states).
class INodeSelector {
 public:
  virtual ~INodeSelector() = default;

  virtual NodeSelectionResult Select(const NodeSelectionRequest& request,
                                     const std::vector<NodeState>& states)
      const = 0;
};

// Reference policy: least-loaded eligible node.
//
// A node is eligible when its availability is kAvailable, its snapshot is
// not stale, it is not overloaded, and it is not explicitly excluded.
// Eligible nodes are ranked
// by ascending dominant load (max of cpu/gpu/disk), then ascending min
// load, then node name — a total order, so ties are deterministic. With a
// pin, only the pinned node can be selected: a pin to a stale, draining,
// unavailable or unknown-availability node yields kNoEligibleNode, and a
// pin to a node absent from the states yields kInvalidRequest.
//
// Duplicate node names in the input are deduplicated (first occurrence
// wins); states with empty node names are ignored.
class LeastLoadedNodeSelector : public INodeSelector {
 public:
  NodeSelectionResult Select(const NodeSelectionRequest& request,
                             const std::vector<NodeState>& states) const
      override;
};

}  // namespace naim
