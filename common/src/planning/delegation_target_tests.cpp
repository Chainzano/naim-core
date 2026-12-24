#include "naim/planning/delegation_target.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::NodeState MakeState(
    const std::string& name, double cpu, double gpu, double disk,
    bool stale = false,
    naim::NodeSelectionAvailability availability =
        naim::NodeSelectionAvailability::kAvailable,
    int gpu_count = 0) {
  naim::NodeState state;
  state.load.node_name = name;
  state.load.cpu = cpu;
  state.load.gpu = gpu;
  state.load.disk = disk;
  state.load.min = std::min({cpu, gpu, disk});
  state.load.max = std::max({cpu, gpu, disk});
  state.load.observed_at_ms = 1000;
  state.load.stale = stale;
  state.availability = availability;
  state.controller_name = name;
  state.gpu_count = gpu_count;
  return state;
}

naim::DelegationRequirements MakeRequirements(
    const std::string& operation = "llm.generate",
    const std::string& backend = "") {
  naim::DelegationRequirements requirements;
  requirements.operation = operation;
  requirements.backend = backend;
  return requirements;
}

// The most free eligible controller wins, even when a less free one has more
// GPUs.
void TestMostFreeWins() {
  const auto states = {
      MakeState("busy-gpu", 0.9, 0.9, 0.9, false,
                naim::NodeSelectionAvailability::kAvailable, 8),
      MakeState("free-cpu", 0.2, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable, 0),
  };
  const auto result = naim::SelectDelegationTarget(states, "self",
                                                   MakeRequirements());
  Expect(result.controller.has_value() && *result.controller == "free-cpu",
         "the most free controller wins");
  std::cout << "ok: delegation-target-most-free-wins\n";
}

// A GPU backend skips CPU-only controllers.
void TestGpuBackendRequiresGpus() {
  const auto states = {
      MakeState("cpu-only", 0.1, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable, 0),
      MakeState("gpu-node", 0.8, 0.8, 0.8, false,
                naim::NodeSelectionAvailability::kAvailable, 4),
  };
  const auto cuda = naim::SelectDelegationTarget(
      states, "self", MakeRequirements("llm.generate", "cuda"));
  Expect(cuda.controller.has_value() && *cuda.controller == "gpu-node",
         "a cuda task skips the CPU-only controller");
  const auto cpu = naim::SelectDelegationTarget(
      states, "self", MakeRequirements("worker.run", "cpu"));
  Expect(cpu.controller.has_value() && *cpu.controller == "cpu-only",
         "a cpu task prefers the freer CPU-only controller");
  std::cout << "ok: delegation-target-gpu-backend\n";
}

// The requester is never its own target; stale/unreachable are never targets;
// overloaded is a target (deprioritized by load, not excluded).
void TestEligibilityRules() {
  const auto states = {
      MakeState("self", 0.0, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable, 0),
      MakeState("stale", 0.0, 0.0, 0.0, /*stale=*/true,
                naim::NodeSelectionAvailability::kAvailable, 0),
      MakeState("draining", 0.0, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kDraining, 0),
      MakeState("overloaded", 0.9, 0.9, 0.9, false,
                naim::NodeSelectionAvailability::kOverloaded, 0),
  };
  const auto result = naim::SelectDelegationTarget(states, "self",
                                                   MakeRequirements());
  Expect(result.controller.has_value() && *result.controller == "overloaded",
         "the only reachable controller (even overloaded) is the target");
  std::cout << "ok: delegation-target-eligibility\n";
}

// Deterministic under input reordering (total order, not order-of-appearance).
void TestDeterministicUnderReordering() {
  const auto a = MakeState("node-a", 0.3, 0.0, 0.0);
  const auto b = MakeState("node-b", 0.3, 0.0, 0.0);
  const auto forward = naim::SelectDelegationTarget({a, b}, "self",
                                                    MakeRequirements());
  const auto reversed = naim::SelectDelegationTarget({b, a}, "self",
                                                     MakeRequirements());
  Expect(forward.controller.has_value() && reversed.controller.has_value(),
         "a target exists");
  Expect(*forward.controller == *reversed.controller,
         "reordering does not change the target");
  Expect(*forward.controller == "node-a", "ties break by node name");
  std::cout << "ok: delegation-target-deterministic\n";
}

// Nobody eligible: no target, and the reason explains why.
void TestNoEligibleTarget() {
  const auto states = {
      MakeState("stale", 0.1, 0.1, 0.1, /*stale=*/true),
      MakeState("down", 0.2, 0.2, 0.2, false,
                naim::NodeSelectionAvailability::kUnavailable),
  };
  const auto result = naim::SelectDelegationTarget(states, "self",
                                                   MakeRequirements());
  Expect(!result.controller.has_value(), "no target is returned");
  Expect(!result.reason.empty(), "the reason explains the absence");
  std::cout << "ok: delegation-target-no-eligible\n";
}

// An empty view: no target, no throw.
void TestEmptyStates() {
  const auto result =
      naim::SelectDelegationTarget({}, "self", MakeRequirements());
  Expect(!result.controller.has_value(), "empty view -> no target");
  std::cout << "ok: delegation-target-empty\n";
}

}  // namespace

// Machine-granular headroom: a controller reporting zero idle machines is
// never a target, and on equal load more idle machines wins.
void TestMachineGranularHeadroom() {
  auto busy = MakeState("busy-c", 0.1, 0.0, 0.1);
  busy.machine_count = 4;
  busy.idle_machine_count = 0;
  auto free = MakeState("free-c", 0.2, 0.0, 0.2);
  free.machine_count = 4;
  free.idle_machine_count = 2;
  const auto only =
      naim::SelectDelegationTarget({busy, free}, "requester",
                                   MakeRequirements());
  Expect(only.controller.value_or("") == "free-c",
         "a controller without idle machines is skipped");
  Expect(only.reason.find("idle machines") != std::string::npos ||
             only.controller.has_value(),
         "the winner is reported");

  // Equal load: a reported idle count beats an unknown one (-1).
  auto tie_a = MakeState("tie-a", 0.3, 0.0, 0.3);
  tie_a.idle_machine_count = 1;
  auto tie_b = MakeState("tie-b", 0.3, 0.0, 0.3);
  tie_b.idle_machine_count = -1;
  const auto tie = naim::SelectDelegationTarget({tie_b, tie_a}, "requester",
                                               MakeRequirements());
  Expect(tie.controller.value_or("") == "tie-a",
         "equal load prefers reported idle machines");
  std::cout << "ok: delegation-target-machine-headroom\n";
}

// platform/model/memory requirements constrain the selection: a controller
// that does not report the capability (or reports a different one) is not
// eligible for the task.
void TestCapabilityRequirementsConstrain() {
  auto with_caps = MakeState("caps", 0.2, 0.0, 0.0, false,
                             naim::NodeSelectionAvailability::kAvailable, 0);
  with_caps.platform = "linux-x64";
  with_caps.model = "llama-70b";
  with_caps.memory_bytes = 64LL * 1024 * 1024 * 1024;
  auto unreported = MakeState("free-but-blind", 0.0, 0.0, 0.0, false,
                              naim::NodeSelectionAvailability::kAvailable, 0);
  const std::vector<naim::NodeState> states = {with_caps, unreported};

  auto requirements = MakeRequirements("llm.generate", "cpu");
  requirements.platform = "linux-x64";
  auto result = naim::SelectDelegationTarget(states, "self", requirements);
  Expect(result.controller.has_value() && *result.controller == "caps",
         "the platform requirement skips the unreported controller");

  requirements.platform.clear();
  requirements.model = "llama-70b";
  result = naim::SelectDelegationTarget(states, "self", requirements);
  Expect(result.controller.has_value() && *result.controller == "caps",
         "the model requirement skips the unreported controller");

  requirements.model = "other-model";
  result = naim::SelectDelegationTarget(states, "self", requirements);
  Expect(!result.controller.has_value(),
         "a model nobody reports selects nobody");

  requirements.model.clear();
  requirements.memory_bytes = 32LL * 1024 * 1024 * 1024;
  result = naim::SelectDelegationTarget(states, "self", requirements);
  Expect(result.controller.has_value() && *result.controller == "caps",
         "the memory floor fits the reporting controller");

  requirements.memory_bytes = 128LL * 1024 * 1024 * 1024;
  result = naim::SelectDelegationTarget(states, "self", requirements);
  Expect(!result.controller.has_value(),
         "the memory floor excludes the controller reporting less");
  std::cout << "ok: delegation-target-capability-requirements\n";
}

int delegation_target_tests() {
  TestMostFreeWins();
  TestGpuBackendRequiresGpus();
  TestEligibilityRules();
  TestDeterministicUnderReordering();
  TestNoEligibleTarget();
  TestEmptyStates();
  TestMachineGranularHeadroom();
  TestCapabilityRequirementsConstrain();
  return 0;
}
