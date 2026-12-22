#include "naim/planning/delegation_target.h"

#include <algorithm>
#include <sstream>

namespace naim {
namespace {

// True when the controller can run the task's backend: a GPU backend needs at
// least one GPU device in the controller's fleet; cpu/empty accepts any.
bool BackendCompatible(const NodeState& state, const DelegationRequirements& requirements) {
  if (requirements.backend.empty() || requirements.backend == "cpu")
    return true;
  return state.gpu_count > 0;
}

// A requirement the controller does not report cannot be honoured: when the
// task names a platform or a model, the controller must report exactly that
// value (a controller reporting none is not eligible for such a task).
bool CapabilityCompatible(const NodeState& state,
                          const DelegationRequirements& requirements) {
  if (!requirements.platform.empty() &&
      state.platform != requirements.platform)
    return false;
  if (!requirements.model.empty() && state.model != requirements.model)
    return false;
  return true;
}

// Total order: most free (lowest dominant load) first, then node name.
bool DelegationBeats(const NodeState* a, const NodeState* b) {
  const double load_a = DominantLoad(a->load);
  const double load_b = DominantLoad(b->load);
  if (load_a != load_b)
    return load_a < load_b;
  // Equal load: prefer the controller that reports more idle machines
  // (machine-granular headroom); unknown (-1) loses to any reported count.
  if (a->idle_machine_count != b->idle_machine_count)
    return a->idle_machine_count > b->idle_machine_count;
  return a->load.node_name < b->load.node_name;
}

}  // namespace

DelegationTargetSelection SelectDelegationTarget(
    const std::vector<NodeState>& states, const std::string& requester,
    const DelegationRequirements& requirements) {
  DelegationTargetSelection result;
  std::vector<const NodeState*> eligible;
  int stale = 0;
  int unreachable = 0;
  int incompatible = 0;
  int no_idle_machines = 0;
  int memory_insufficient = 0;
  for (const auto& state : states) {
    if (state.load.node_name == requester)
      continue;
    if (state.load.stale) {
      ++stale;
      continue;
    }
    if (state.availability != NodeSelectionAvailability::kAvailable &&
        state.availability != NodeSelectionAvailability::kOverloaded) {
      ++unreachable;
      continue;
    }
    if (!BackendCompatible(state, requirements)) {
      ++incompatible;
      continue;
    }
    if (!CapabilityCompatible(state, requirements)) {
      ++incompatible;
      continue;
    }
    // A memory floor: the controller must report at least the requested
    // bytes; an unreported (0) fleet memory never satisfies a floor.
    if (requirements.memory_bytes > 0 &&
        state.memory_bytes < requirements.memory_bytes) {
      ++memory_insufficient;
      continue;
    }
    // A controller that reports zero idle machines cannot run the task right
    // now, even when its aggregate load still looks free.
    if (state.idle_machine_count == 0) {
      ++no_idle_machines;
      continue;
    }
    eligible.push_back(&state);
  }

  if (eligible.empty()) {
    std::ostringstream reason;
    reason << "no eligible delegation target";
    if (stale > 0)
      reason << " (" << stale << " stale)";
    if (unreachable > 0)
      reason << " (" << unreachable << " unreachable)";
    if (incompatible > 0)
      reason << " (" << incompatible << " hardware-incompatible)";
    if (no_idle_machines > 0)
      reason << " (" << no_idle_machines << " without idle machines)";
    if (memory_insufficient > 0)
      reason << " (" << memory_insufficient << " memory-insufficient)";
    result.reason = reason.str();
    return result;
  }

  std::sort(eligible.begin(), eligible.end(), DelegationBeats);
  const NodeState* winner = eligible.front();
  result.controller = winner->load.node_name;
  std::ostringstream reason;
  reason << "selected '" << winner->load.node_name << "' - most free eligible "
         << "controller (dominant load " << DominantLoad(winner->load)
         << ", gpu_count " << winner->gpu_count << ")";
  result.reason = reason.str();
  return result;
}

}  // namespace naim
