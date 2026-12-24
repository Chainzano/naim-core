#include "naim/planning/network_leader_election.h"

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

// Builds a NodeState with min/max derived from the three dimensions, the
// same way telemetry aggregation does, plus the topology/capability fields
// (direct_connections, gpu_count) the leader election ranks by.
naim::NodeState MakeState(
    const std::string& name, double cpu, double gpu, double disk,
    bool stale = false,
    naim::NodeSelectionAvailability availability =
        naim::NodeSelectionAvailability::kAvailable,
    int direct_connections = 0, int gpu_count = 0) {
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
  state.direct_connections = direct_connections;
  state.gpu_count = gpu_count;
  return state;
}

// Most direct connections wins, even when a less-connected node is freer.
void TestMostDirectConnectionsWins() {
  const auto states = {
      MakeState("hub", 0.9, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kOverloaded,
                /*direct=*/5, /*gpu=*/0),
      MakeState("edge", 0.1, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable,
                /*direct=*/2, /*gpu=*/0),
  };
  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "election succeeds");
  Expect(result.scope == naim::NodeSelectionScope::kGlobal,
         "election reports the global scope");
  Expect(result.leader.has_value() && *result.leader == "hub",
         "the most-connected controller wins despite its load");
  std::cout << "ok: network-leader-election-most-connected-wins\n";
}

// A tie on direct connections prefers the CPU-only node (fewer GPUs).
void TestCpuOnlyPreferredOverGpu() {
  const auto states = {
      MakeState("gpu-node", 0.2, 0.2, 0.2, false,
                naim::NodeSelectionAvailability::kAvailable,
                /*direct=*/3, /*gpu=*/4),
      MakeState("cpu-node", 0.4, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable,
                /*direct=*/3, /*gpu=*/0),
  };
  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.leader.has_value() && *result.leader == "cpu-node",
         "the CPU-only node is preferred over the GPU node");
  std::cout << "ok: network-leader-election-cpu-only-preferred\n";
}

// A tie on direct connections and GPUs falls to the lower dominant load.
void TestLowerLoadPreferredOnTie() {
  const auto states = {
      MakeState("busy", 0.7, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable, 3, 0),
      MakeState("idle", 0.2, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable, 3, 0),
  };
  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.leader.has_value() && *result.leader == "idle",
         "the lower dominant load wins on a degree+gpu tie");
  std::cout << "ok: network-leader-election-lower-load-preferred\n";
}

// An overloaded (high-CPU) controller is deprioritized but NOT excluded: it
// leads when it is the only (or the best) eligible controller.
void TestOverloadedDeprioritizedNotExcluded() {
  const auto single = {MakeState(
      "solo", 0.9, 0.9, 0.9, false,
      naim::NodeSelectionAvailability::kOverloaded, /*direct=*/3, /*gpu=*/0)};
  const auto solo_result = naim::ElectNetworkLeader(single);
  Expect(solo_result.leader.has_value() && *solo_result.leader == "solo",
         "an overloaded node is not excluded when it is the only candidate");

  const auto both = {
      MakeState("hot", 0.9, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kOverloaded, 3, 0),
      MakeState("cool", 0.2, 0.0, 0.0, false,
                naim::NodeSelectionAvailability::kAvailable, 3, 0),
  };
  const auto both_result = naim::ElectNetworkLeader(both);
  Expect(both_result.leader.has_value() && *both_result.leader == "cool",
         "a freer equally-connected node is preferred over the overloaded one");
  std::cout << "ok: network-leader-election-overloaded-deprioritized\n";
}

// Determinism: the same states always elect the same leader.
void TestDeterministicRepeated() {
  const auto states = {
      MakeState("node-zulu", 0.3, 0.4, 0.5),
      MakeState("node-alpha", 0.3, 0.4, 0.5),
  };

  const auto first = naim::ElectNetworkLeader(states);
  const auto second = naim::ElectNetworkLeader(states);
  Expect(first.leader.has_value() && second.leader.has_value(),
         "candidates exist");
  Expect(*first.leader == *second.leader, "repeated election is identical");
  Expect(*first.leader == "node-alpha", "ties break by node name");
  Expect(first.reason == second.reason, "reason is stable");
  Expect(first.candidates.size() == second.candidates.size(),
         "candidates are stable");
  std::cout << "ok: network-leader-election-deterministic\n";
}

// Stale controllers are never elected: the next fresh node wins.
void TestStaleExcluded() {
  std::vector<naim::NodeState> states = {
      MakeState("node-east-1", 0.1, 0.1, 0.1),
      MakeState("node-west-1", 0.2, 0.3, 0.4),
  };

  states[0].load.stale = true;
  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.leader.has_value() && *result.leader == "node-west-1",
         "stale leader candidate is skipped");
  std::cout << "ok: network-leader-election-stale-excluded\n";
}

// Draining, unavailable and unknown controllers are never elected — the next
// reachable controller wins (even a less-connected one).
void TestAvailabilityExcluded() {
  const auto states = {
      MakeState("node-draining", 0.1, 0.1, 0.1, false,
                naim::NodeSelectionAvailability::kDraining, 9, 0),
      MakeState("node-down", 0.2, 0.2, 0.2, false,
                naim::NodeSelectionAvailability::kUnavailable, 9, 0),
      MakeState("node-unknown", 0.3, 0.3, 0.3, false,
                naim::NodeSelectionAvailability::kUnknown, 9, 0),
      MakeState("node-best", 0.5, 0.5, 0.5, false,
                naim::NodeSelectionAvailability::kAvailable, 1, 0),
  };

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.leader.has_value() && *result.leader == "node-best",
         "draining/unavailable/unknown controllers are never elected");
  std::cout << "ok: network-leader-election-availability-excluded\n";
}

// Nobody fresh/eligible: the network has no leader — nullopt, no throw.
void TestNoEligibleLeader() {
  const auto states = {
      MakeState("node-east-1", 0.1, 0.1, 0.1, /*stale=*/true),
      MakeState("node-west-1", 0.2, 0.2, 0.2, /*stale=*/true),
  };

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "no eligible controller -> no selection");
  Expect(!result.leader.has_value(), "no leader is returned");
  Expect(!result.reason.empty(), "the reason explains the absence");
  std::cout << "ok: network-leader-election-no-eligible\n";
}

// Empty snapshot: no leader, no throw.
void TestEmptyStates() {
  const auto result = naim::ElectNetworkLeader({});
  Expect(result.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "empty states -> no selection");
  Expect(!result.leader.has_value(), "no leader with zero states");
  std::cout << "ok: network-leader-election-empty\n";
}

// Duplicate node names are deduplicated — first occurrence wins.
void TestDuplicateNodeNames() {
  const auto states = {
      MakeState("node-dup", 0.9, 0.9, 0.9),
      MakeState("node-dup", 0.1, 0.1, 0.1),
  };

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.leader.has_value() && *result.leader == "node-dup",
         "duplicate name is deduplicated");
  int count = 0;
  for (const auto& candidate : result.candidates) {
    if (candidate.node_name == "node-dup") {
      ++count;
    }
  }
  Expect(count == 1, "duplicate node appears exactly once");
  std::cout << "ok: network-leader-election-duplicate-names\n";
}

// Reordering the input never changes the elected leader (the ranking is a
// total order, not order-of-appearance).
void TestDeterministicUnderReordering() {
  const auto a = MakeState("node-a", 0.3, 0.0, 0.0, false,
                           naim::NodeSelectionAvailability::kAvailable, 4, 0);
  const auto b = MakeState("node-b", 0.5, 0.0, 0.0, false,
                           naim::NodeSelectionAvailability::kAvailable, 4, 2);
  const auto c = MakeState("node-c", 0.5, 0.0, 0.0, false,
                           naim::NodeSelectionAvailability::kAvailable, 2, 0);
  const auto forward = naim::ElectNetworkLeader({a, b, c});
  const auto reversed = naim::ElectNetworkLeader({c, b, a});
  Expect(forward.leader.has_value() && reversed.leader.has_value(),
         "candidates exist");
  Expect(*forward.leader == *reversed.leader,
         "reordering the input does not change the leader");
  // a: degree 4 (best), CPU-only; b: degree 4 but 2 GPUs; c: degree 2.
  Expect(*forward.leader == "node-a",
         "the most-connected, CPU-only node wins regardless of order");
  std::cout << "ok: network-leader-election-reorder-stable\n";
}

// No self-info, so no self-preference: a lone node is elected even when
// the caller is that node — self-election is normal.
void TestSelfElectionIsJustANode() {
  const auto states = {MakeState("node-only", 0.5, 0.5, 0.5)};

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.leader.has_value() && *result.leader == "node-only",
         "the only node is elected");
  std::cout << "ok: network-leader-election-self-is-normal\n";
}

// The candidates payload carries the full ranked list: eligible first with
// 1-based ranks, then excluded (rank 0) with an exclusion reason. An
// overloaded node is eligible (ranked), not excluded.
void TestCandidatesPayload() {
  const auto states = {
      MakeState("node-best", 0.1, 0.1, 0.1, false,
                naim::NodeSelectionAvailability::kAvailable, 5, 0),
      MakeState("node-second", 0.4, 0.4, 0.4, false,
                naim::NodeSelectionAvailability::kAvailable, 3, 0),
      MakeState("node-stale", 0.2, 0.2, 0.2, /*stale=*/true,
                naim::NodeSelectionAvailability::kAvailable, 5, 0),
      MakeState("node-overloaded", 0.9, 0.9, 0.9, false,
                naim::NodeSelectionAvailability::kOverloaded, 3, 0),
  };

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.candidates.size() == 4, "every unique node appears exactly once");
  // Eligible first (ranked): best (deg 5), second (deg 3, load .4),
  // overloaded (deg 3, load .9); then excluded: stale (rank 0).
  Expect(result.candidates[0].node_name == "node-best" &&
             result.candidates[0].rank == 1 &&
             result.candidates[0].exclusion_reason ==
                 naim::NodeExclusionReason::kNone,
         "top eligible candidate carries rank 1");
  Expect(result.candidates[1].node_name == "node-second" &&
             result.candidates[1].rank == 2,
         "second eligible candidate carries rank 2");
  Expect(result.candidates[2].node_name == "node-overloaded" &&
             result.candidates[2].rank == 3 &&
             result.candidates[2].exclusion_reason ==
                 naim::NodeExclusionReason::kNone,
         "the overloaded node is eligible and ranked, not excluded");
  Expect(result.candidates[3].node_name == "node-stale" &&
             result.candidates[3].rank == 0 &&
             result.candidates[3].exclusion_reason ==
                 naim::NodeExclusionReason::kStale,
         "excluded candidate carries rank 0 and its reason");
  std::cout << "ok: network-leader-election-candidates-payload\n";
}

// Exclusion priority: stale is the most actionable reason and beats overload.
void TestStaleReasonBeatsOverloaded() {
  const auto states = {
      MakeState("node-stale-overloaded", 0.1, 0.1, 0.1, /*stale=*/true,
                naim::NodeSelectionAvailability::kOverloaded),
      MakeState("node-best", 0.5, 0.5, 0.5),
  };

  const auto result = naim::ElectNetworkLeader(states);
  for (const auto& candidate : result.candidates) {
    if (candidate.node_name == "node-stale-overloaded") {
      Expect(candidate.exclusion_reason == naim::NodeExclusionReason::kStale,
             "stale is reported over overloaded");
      std::cout << "ok: network-leader-election-stale-priority\n";
      return;
    }
  }
  Expect(false, "node-stale-overloaded candidate is present");
}

// The reason names the winner — an observability-ready payload.
void TestReasonCarriesWinner() {
  const auto states = {MakeState("node-best", 0.4, 0.4, 0.4)};

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "election succeeds");
  Expect(result.reason.find("node-best") != std::string::npos,
         "reason mentions the winner");
  std::cout << "ok: network-leader-election-reason-names-winner\n";
}

// The no-eligible reason explains the absence instead of going silent.
void TestNoEligibleReasonExplains() {
  const auto states = {
      MakeState("node-east", 0.1, 0.1, 0.1, /*stale=*/true),
      MakeState("node-west", 0.2, 0.2, 0.2, /*stale=*/true),
  };

  const auto result = naim::ElectNetworkLeader(states);
  Expect(result.reason.find("no eligible node") != std::string::npos,
         "reason names the absence");
  Expect(result.reason.find("stale") != std::string::npos,
         "reason explains the exclusion");
  std::cout << "ok: network-leader-election-no-eligible-reason\n";
}

}  // namespace

int network_leader_election_tests() {
  TestMostDirectConnectionsWins();
  TestCpuOnlyPreferredOverGpu();
  TestLowerLoadPreferredOnTie();
  TestOverloadedDeprioritizedNotExcluded();
  TestDeterministicRepeated();
  TestDeterministicUnderReordering();
  TestStaleExcluded();
  TestAvailabilityExcluded();
  TestNoEligibleLeader();
  TestEmptyStates();
  TestDuplicateNodeNames();
  TestSelfElectionIsJustANode();
  TestCandidatesPayload();
  TestStaleReasonBeatsOverloaded();
  TestReasonCarriesWinner();
  TestNoEligibleReasonExplains();
  return 0;
}
