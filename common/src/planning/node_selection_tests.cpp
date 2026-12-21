#include "naim/planning/node_selection.h"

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
// same way telemetry aggregation does.
naim::NodeState MakeState(
    const std::string& name, double cpu, double gpu, double disk,
    bool stale = false,
    naim::NodeSelectionAvailability availability =
        naim::NodeSelectionAvailability::kAvailable) {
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
  return state;
}

const naim::NodeSelectionCandidate* FindCandidate(
    const naim::NodeSelectionResult& result, const std::string& name) {
  for (const auto& candidate : result.candidates) {
    if (candidate.node_name == name) {
      return &candidate;
    }
  }
  return nullptr;
}

void TestStateCarriesSnapshot() {
  const auto state =
      MakeState("node-a", 0.1, 0.2, 0.3, /*stale=*/true,
                naim::NodeSelectionAvailability::kDraining);

  Expect(state.load.node_name == "node-a", "node name carried");
  Expect(state.load.cpu == 0.1 && state.load.gpu == 0.2 &&
             state.load.disk == 0.3 && state.load.min == 0.1 &&
             state.load.max == 0.3,
         "aggregate load carried");
  Expect(state.load.observed_at_ms == 1000, "observed_at carried");
  Expect(state.load.stale, "stale flag carried");
  Expect(state.availability == naim::NodeSelectionAvailability::kDraining,
         "availability carried");

  // Defaults: a fresh snapshot on an unreported node is not yet eligible.
  naim::NodeState fresh;
  fresh.load.node_name = "node-b";
  Expect(fresh.availability == naim::NodeSelectionAvailability::kUnknown,
         "availability defaults to unknown");
  Expect(!fresh.load.stale, "snapshot defaults to not stale");
  std::cout << "ok: node-selection-state-carries-snapshot\n";
}

void TestLeastLoadedByDominant() {
  const naim::NodeState a = MakeState("node-a", 0.5, 0.0, 0.0);
  const naim::NodeState b = MakeState("node-b", 0.1, 0.2, 0.4);
  const naim::NodeState c = MakeState("node-c", 0.9, 0.9, 0.9);

  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {a, b, c});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "least dominant load wins (node-b 0.4 < node-a 0.5)");
  Expect(result.reason.find("node-b") != std::string::npos,
         "reason names the selected node");
  std::cout << "ok: node-selection-least-loaded-by-dominant\n";
}

void TestStaleExcluded() {
  const naim::NodeState fresh_loaded = MakeState("node-a", 0.3, 0.3, 0.3);
  const naim::NodeState stale_free = MakeState("node-b", 0.0, 0.0, 0.0,
                                               /*stale=*/true);
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {stale_free, fresh_loaded});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "a fresh node is still selectable");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-a",
         "stale node is never treated as free");
  const auto* stale_candidate = FindCandidate(result, "node-b");
  Expect(stale_candidate != nullptr, "stale node still listed");
  Expect(stale_candidate != nullptr &&
             stale_candidate->exclusion_reason ==
                 naim::NodeExclusionReason::kStale,
         "stale reason recorded");

  const naim::NodeSelectionResult all_stale =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {stale_free, stale_free});
  Expect(all_stale.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "all stale means no eligible node");
  Expect(!all_stale.selected_node.has_value(), "nothing selected");
  Expect(all_stale.reason.find("1 stale") != std::string::npos,
         "reason summarizes stale count (deduplicated)");
  std::cout << "ok: node-selection-stale-excluded\n";
}

void TestAvailabilityExcluded() {
  const naim::NodeState draining = MakeState(
      "node-a", 0.0, 0.0, 0.0, false,
      naim::NodeSelectionAvailability::kDraining);
  const naim::NodeState down = MakeState(
      "node-b", 0.0, 0.0, 0.0, false,
      naim::NodeSelectionAvailability::kUnavailable);
  const naim::NodeState unknown = MakeState(
      "node-c", 0.0, 0.0, 0.0, false,
      naim::NodeSelectionAvailability::kUnknown);
  const naim::NodeState available = MakeState("node-d", 0.5, 0.5, 0.5);

  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {draining, down, unknown,
                                              available});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "available node is selectable");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-d",
         "only the available node is selected");

  const naim::NodeSelectionResult none_available =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {draining, down, unknown});
  Expect(none_available.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "no available node means no eligible node");
  Expect(none_available.reason.find("draining") != std::string::npos &&
             none_available.reason.find("unavailable") != std::string::npos &&
             none_available.reason.find("unknown-availability") !=
                 std::string::npos,
         "reason summarizes every availability exclusion");
  std::cout << "ok: node-selection-availability-excluded\n";
}

void TestPinRespected() {
  const naim::NodeState loaded = MakeState("node-a", 0.5, 0.5, 0.5);
  const naim::NodeState free_node = MakeState("node-b", 0.1, 0.1, 0.1);

  naim::NodeSelectionRequest request;
  request.pinned_node_name = "node-a";
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(request,
                                             {free_node, loaded});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "pinned eligible node is selected");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-a",
         "pin wins over least-loaded");
  const auto* other = FindCandidate(result, "node-b");
  Expect(other != nullptr &&
             other->exclusion_reason ==
                 naim::NodeExclusionReason::kPinnedToOtherNode,
         "other nodes carry the pin exclusion");
  std::cout << "ok: node-selection-pin-respected\n";
}

void TestPinToStaleRejected() {
  const naim::NodeState stale_pinned = MakeState("node-a", 0.0, 0.0, 0.0,
                                                 /*stale=*/true);
  const naim::NodeState free_node = MakeState("node-b", 0.1, 0.1, 0.1);

  naim::NodeSelectionRequest request;
  request.pinned_node_name = "node-a";
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(request,
                                             {stale_pinned, free_node});
  Expect(result.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "pin does not override freshness");
  Expect(!result.selected_node.has_value(), "nothing selected");
  Expect(result.reason.find("node-a") != std::string::npos &&
             result.reason.find("stale") != std::string::npos,
         "reason explains the pinned node is stale");
  std::cout << "ok: node-selection-pin-stale-rejected\n";
}

void TestPinToAbsentNodeInvalid() {
  const naim::NodeState free_node = MakeState("node-b", 0.1, 0.1, 0.1);

  naim::NodeSelectionRequest request;
  request.pinned_node_name = "ghost";
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(request, {free_node});
  Expect(result.outcome == naim::NodeSelectionOutcome::kInvalidRequest,
         "pin to an unknown node is an invalid request");
  Expect(!result.selected_node.has_value(), "nothing selected");
  Expect(result.reason.find("ghost") != std::string::npos,
         "reason names the missing pinned node");
  std::cout << "ok: node-selection-pin-absent-invalid\n";
}

void TestExcludeRespected() {
  const naim::NodeState free_node = MakeState("node-a", 0.1, 0.1, 0.1);
  const naim::NodeState loaded = MakeState("node-b", 0.2, 0.2, 0.2);

  naim::NodeSelectionRequest request;
  request.excluded_node_names = {"node-a"};
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(request, {free_node, loaded});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds with an exclusion");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "excluded node is not selected");
  const auto* excluded = FindCandidate(result, "node-a");
  Expect(excluded != nullptr &&
             excluded->exclusion_reason ==
                 naim::NodeExclusionReason::kExplicitlyExcluded,
         "exclusion reason recorded");
  std::cout << "ok: node-selection-exclude-respected\n";
}

void TestDeterministicTieBreak() {
  // Same dominant load (0.4): node-a min 0.2, node-b min 0.1, node-c min 0.1.
  const naim::NodeState a = MakeState("node-a", 0.4, 0.2, 0.2);
  const naim::NodeState b = MakeState("node-b", 0.4, 0.1, 0.1);
  const naim::NodeState c = MakeState("node-c", 0.1, 0.1, 0.4);

  const naim::LeastLoadedNodeSelector selector;
  const naim::NodeSelectionRequest request;
  const std::vector<std::vector<naim::NodeState>> inputs = {
      {a, b, c}, {c, a, b}, {b, c, a}};
  for (const auto& input : inputs) {
    const naim::NodeSelectionResult result = selector.Select(request, input);
    Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
           "selection succeeds regardless of input order");
    Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
           "tie broken by min load, then node name");
  }
  std::cout << "ok: node-selection-deterministic-tie-break\n";
}

void TestRankedCandidatesComplete() {
  const naim::NodeState eligible_b = MakeState("node-b", 0.1, 0.1, 0.1);
  const naim::NodeState eligible_a = MakeState("node-a", 0.3, 0.3, 0.3);
  const naim::NodeState stale_c = MakeState("node-c", 0.0, 0.0, 0.0,
                                            /*stale=*/true);
  const naim::NodeState excluded_d = MakeState("node-d", 0.2, 0.2, 0.2);

  naim::NodeSelectionRequest request;
  request.excluded_node_names = {"node-d"};
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(
          request, {eligible_a, stale_c, eligible_b, excluded_d});

  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds");
  Expect(result.candidates.size() == 4,
         "every unique input node appears exactly once");
  Expect(result.candidates[0].node_name == "node-b" &&
             result.candidates[0].rank == 1 &&
             result.candidates[0].exclusion_reason ==
                 naim::NodeExclusionReason::kNone,
         "rank 1 is the least loaded eligible node");
  Expect(result.candidates[1].node_name == "node-a" &&
             result.candidates[1].rank == 2,
         "eligible nodes are ranked by load");
  Expect(result.candidates[2].node_name == "node-c" &&
             result.candidates[2].rank == 0 &&
             result.candidates[2].exclusion_reason ==
                 naim::NodeExclusionReason::kStale,
         "stale node listed after eligible ones with a reason");
  Expect(result.candidates[3].node_name == "node-d" &&
             result.candidates[3].rank == 0 &&
             result.candidates[3].exclusion_reason ==
                 naim::NodeExclusionReason::kExplicitlyExcluded,
         "excluded node listed with its reason");
  std::cout << "ok: node-selection-ranked-candidates-complete\n";
}

void TestEmptyStates() {
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {});
  Expect(result.outcome == naim::NodeSelectionOutcome::kNoEligibleNode,
         "empty input yields no eligible node");
  Expect(!result.selected_node.has_value(), "nothing selected");
  Expect(result.candidates.empty(), "no candidates");
  Expect(!result.reason.empty(), "reason is always populated");
  std::cout << "ok: node-selection-empty-states\n";
}

void TestPureAndDeterministic() {
  const naim::NodeState a = MakeState("node-a", 0.2, 0.5, 0.2);
  const naim::NodeState b = MakeState("node-b", 0.5, 0.2, 0.5,
                                      /*stale=*/true);
  naim::NodeSelectionRequest request;
  request.resource_class = "gpu";
  request.excluded_node_names = {};
  request.deadline_ms = 123456;
  const std::vector<naim::NodeState> states = {a, b};

  const naim::LeastLoadedNodeSelector selector;
  const naim::NodeSelectionResult first = selector.Select(request, states);
  const naim::NodeSelectionResult second = selector.Select(request, states);

  Expect(first.outcome == second.outcome, "outcome is stable");
  Expect(first.selected_node == second.selected_node,
         "selected node is stable");
  Expect(first.reason == second.reason, "reason is stable");
  Expect(first.candidates.size() == second.candidates.size(),
         "candidate count is stable");
  for (std::size_t i = 0; i < first.candidates.size(); ++i) {
    Expect(first.candidates[i].node_name == second.candidates[i].node_name &&
               first.candidates[i].rank == second.candidates[i].rank &&
               first.candidates[i].exclusion_reason ==
                   second.candidates[i].exclusion_reason,
           "candidate ordering is stable");
  }
  std::cout << "ok: node-selection-pure-deterministic\n";
}

void TestStringHelpers() {
  const naim::NodeSelectionAvailability availabilities[] = {
      naim::NodeSelectionAvailability::kUnknown,
      naim::NodeSelectionAvailability::kAvailable,
      naim::NodeSelectionAvailability::kDraining,
      naim::NodeSelectionAvailability::kUnavailable,
      naim::NodeSelectionAvailability::kOverloaded,
  };
  for (const auto availability : availabilities) {
    const char* text = naim::NodeSelectionAvailabilityToString(availability);
    Expect(text != nullptr && text[0] != '\0', "availability has a label");
  }

  const naim::NodeExclusionReason reasons[] = {
      naim::NodeExclusionReason::kNone,
      naim::NodeExclusionReason::kStale,
      naim::NodeExclusionReason::kOverloaded,
      naim::NodeExclusionReason::kDraining,
      naim::NodeExclusionReason::kUnavailable,
      naim::NodeExclusionReason::kUnknownAvailability,
      naim::NodeExclusionReason::kPinnedToOtherNode,
      naim::NodeExclusionReason::kExplicitlyExcluded,
  };
  for (const auto reason : reasons) {
    const char* text = naim::NodeExclusionReasonToString(reason);
    Expect(text != nullptr && text[0] != '\0', "reason has a label");
  }
  Expect(std::string(naim::NodeExclusionReasonToString(
             naim::NodeExclusionReason::kNone)) == "eligible",
         "kNone reads as eligible");
  std::cout << "ok: node-selection-string-helpers\n";
}

void TestPinHandoffSufficient() {
  // The selected value is exactly what the hand-off rule passes to the
  // node's local placement logic: requested_node_name == selected_node.
  const naim::NodeState pinned = MakeState("node-a", 0.7, 0.7, 0.7);
  const naim::NodeState free_node = MakeState("node-b", 0.2, 0.2, 0.2);

  naim::NodeSelectionRequest request;
  request.pinned_node_name = "node-a";
  request.resource_class = "gpu";
  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(request, {free_node, pinned});

  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "pinned eligible node is selected");
  Expect(result.selected_node.has_value() &&
             *result.selected_node == *request.pinned_node_name,
         "selected value is directly usable as the local requested_node_name");
  Expect(!result.reason.empty(), "reason is populated");
  std::cout << "ok: node-selection-pin-handoff-sufficient\n";
}

void TestDedupFirstWins() {
  // First occurrence of a node name wins; the duplicate is ignored even if
  // it carries a more attractive load.
  const naim::NodeState a_loaded = MakeState("node-a", 0.3, 0.3, 0.3);
  const naim::NodeState a_free = MakeState("node-a", 0.0, 0.0, 0.0);
  const naim::NodeState b = MakeState("node-b", 0.2, 0.2, 0.2);

  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(
          naim::NodeSelectionRequest{}, {a_loaded, a_free, b});

  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "duplicate does not lower the first occurrence's load");
  const auto* a = FindCandidate(result, "node-a");
  Expect(a != nullptr, "node-a appears once");
  Expect(a != nullptr && a->dominant_load == 0.3,
         "first occurrence's load is kept");
  std::cout << "ok: node-selection-dedup-first-wins\n";
}

void TestOverloadedExcluded() {
  naim::NodeState a = MakeState("node-a", 0.9, 0.0, 0.0);
  a.availability = naim::NodeSelectionAvailability::kOverloaded;
  const naim::NodeState b = MakeState("node-b", 0.3, 0.3, 0.3);

  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {a, b});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "healthy node still selectable");
  Expect(result.selected_node.has_value() && *result.selected_node == "node-b",
         "healthy node selected over the overloaded one");
  const auto* a_cand = FindCandidate(result, "node-a");
  Expect(a_cand != nullptr &&
             a_cand->exclusion_reason == naim::NodeExclusionReason::kOverloaded,
         "overloaded node carries the kOverloaded exclusion reason");
  // Stale keeps priority over overloaded (documented exclusion order).
  naim::NodeState s = MakeState("node-s", 0.1, 0.1, 0.1, /*stale=*/true);
  s.availability = naim::NodeSelectionAvailability::kOverloaded;
  const naim::NodeSelectionResult s_result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {s, b});
  const auto* s_cand = FindCandidate(s_result, "node-s");
  Expect(s_cand != nullptr &&
             s_cand->exclusion_reason == naim::NodeExclusionReason::kStale,
         "stale outranks overloaded");
  std::cout << "ok: node-selection-overloaded-excluded\n";
}

void TestOriginAndScopeCarried() {
  naim::NodeState a = MakeState("node-a", 0.2, 0.2, 0.2);
  a.controller_name = "controller-east";
  naim::NodeState b = MakeState("node-b", 0.4, 0.4, 0.4);
  b.controller_name = "controller-west";

  const naim::NodeSelectionResult result =
      naim::LeastLoadedNodeSelector{}.Select(naim::NodeSelectionRequest{},
                                             {a, b});
  Expect(result.outcome == naim::NodeSelectionOutcome::kSelected,
         "selection succeeds");
  const auto* a_cand = FindCandidate(result, "node-a");
  const auto* b_cand = FindCandidate(result, "node-b");
  Expect(a_cand != nullptr && a_cand->controller_name == "controller-east",
         "selected candidate carries its controller origin");
  Expect(b_cand != nullptr && b_cand->controller_name == "controller-west",
         "excluded candidate carries its controller origin");
  Expect(result.scope == naim::NodeSelectionScope::kLocal,
         "local implementations default to the kLocal scope");
  std::cout << "ok: node-selection-origin-and-scope-carried\n";
}

}  // namespace

int node_selection_tests() {
  TestStateCarriesSnapshot();
  TestLeastLoadedByDominant();
  TestStaleExcluded();
  TestAvailabilityExcluded();
  TestPinRespected();
  TestPinToStaleRejected();
  TestPinToAbsentNodeInvalid();
  TestExcludeRespected();
  TestDeterministicTieBreak();
  TestRankedCandidatesComplete();
  TestEmptyStates();
  TestPureAndDeterministic();
  TestStringHelpers();
  TestPinHandoffSufficient();
  TestDedupFirstWins();
  TestOverloadedExcluded();
  TestOriginAndScopeCarried();
  return 0;
}
