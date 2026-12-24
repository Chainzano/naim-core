#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "naim/planning/node_selection.h"

namespace naim {

// The hardware/runtime requirements of a task the network leader matches
// against the gossiped controller states when picking a delegation target.
// Only the fields a controller can actually be matched on live here: the
// gossiped view carries the aggregate load, the fleet GPU count, the reported
// platform/model and the fleet memory. A requirement the controller does not
// report makes it ineligible for that task.
struct DelegationRequirements {
  // The task operation (e.g. "llm.generate"); empty means "any".
  std::string operation;
  // "", "cpu", "cuda", "rocm" or "vulkan". A GPU backend (cuda/rocm/vulkan)
  // requires a controller with gpu_count > 0; "cpu" (or empty) accepts any
  // eligible controller.
  std::string backend;
  // Matched against the controller's reported platform (exact match); a
  // controller that reports none is not eligible for a platform task.
  std::string platform;
  // Matched against the controller's reported model (exact match), same rule.
  std::string model;
  // A byte floor: the controller must report at least this much fleet memory
  // (0 in the requirement = no floor; 0 reported = not reported).
  std::int64_t memory_bytes = 0;
};

// Outcome of a delegation-target selection: the elected controller (nullopt
// when no controller is eligible/compatible) plus an observability reason.
struct DelegationTargetSelection {
  std::optional<std::string> controller;
  std::string reason;
};

// Pure, deterministic delegation-target selection for the network leader
// (the dynamic replacement for the administrator-assigned delegate list):
//   - eligible: fresh (not stale) and reachable (kAvailable or kOverloaded —
//     an overloaded controller is deprioritized by its load, not excluded),
//     excluding the requesting controller itself;
//   - hardware compatible: a GPU backend (cuda/rocm/vulkan) requires
//     gpu_count > 0; a cpu/empty backend accepts any eligible controller;
//   - ranked by ascending dominant load (the most free controller first —
//     "its internal hosts are maximally free"), ties break by node name.
// No clock and no IO: freshness is already classified in the states, and the
// caller (the leader) supplies the snapshot it captured.
DelegationTargetSelection SelectDelegationTarget(
    const std::vector<NodeState>& states, const std::string& requester,
    const DelegationRequirements& requirements);

}  // namespace naim
