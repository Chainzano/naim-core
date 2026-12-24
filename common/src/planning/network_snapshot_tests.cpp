#include "naim/planning/network_snapshot.h"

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
    const std::string& controller_name = "") {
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
  state.controller_name = controller_name;
  return state;
}

// A source with a fixed scripted answer.
class ScriptedSource final : public naim::INetworkSnapshotSource {
 public:
  explicit ScriptedSource(std::vector<naim::NodeState> states)
      : states_(std::move(states)) {}

  std::vector<naim::NodeState> CurrentNodeStates(std::int64_t now_ms) const override {
    last_now_ms = now_ms;
    return states_;
  }

  std::vector<naim::NodeState> states_;
  mutable std::int64_t last_now_ms = 0;
};

// An in-memory store that records what was saved.
class InMemorySnapshotStore final : public naim::INetworkSnapshotStore {
 public:
  explicit InMemorySnapshotStore(bool fail = false) : fail_(fail) {}

  bool Save(const naim::NetworkSnapshot& snapshot) override {
    ++save_count;
    if (fail_) {
      return false;
    }
    saved = snapshot;
    return true;
  }

  std::optional<naim::NetworkSnapshot> LoadLatest() const override {
    return saved;
  }

  bool fail_ = false;
  int save_count = 0;
  naim::NetworkSnapshot saved;
};

void TestCollectDedupesAndIgnoresEmptyNames() {
  naim::NodeState empty;
  empty.load.node_name = "";
  const ScriptedSource source({
      MakeState("node-b", 0.2, 0.2, 0.2),
      MakeState("node-a", 0.1, 0.1, 0.1),
      empty,
      MakeState("node-a", 0.9, 0.9, 0.9),  // duplicate: first wins
  });

  const auto snapshot =
      naim::CollectNetworkSnapshot(source, "ctrl-1", /*now_ms=*/5000);
  Expect(snapshot.nodes.size() == 2, "duplicates and empty names folded");
  Expect(snapshot.nodes.at("node-a").load.cpu == 0.1,
         "duplicate: first occurrence wins");
  Expect(snapshot.nodes.at("node-b").load.cpu == 0.2, "unique name kept");
  std::cout << "ok: network-snapshot-collect-dedupes\n";
}

void TestCollectStampsOriginAndTime() {
  const ScriptedSource source({MakeState("node-a", 0.1, 0.1, 0.1)});
  const auto snapshot =
      naim::CollectNetworkSnapshot(source, "ctrl-1", /*now_ms=*/12345);
  Expect(snapshot.captured_at_ms == 12345, "captured_at stamped");
  Expect(snapshot.controller_name == "ctrl-1", "origin stamped");
  Expect(source.last_now_ms == 12345, "source queried at now_ms");
  std::cout << "ok: network-snapshot-collect-stamps\n";
}

void TestAsNodeStatesDeterministicOrder() {
  const ScriptedSource source(
      {MakeState("node-b", 0.2, 0.2, 0.2), MakeState("node-a", 0.1, 0.1, 0.1)});
  const auto snapshot =
      naim::CollectNetworkSnapshot(source, "ctrl-1", /*now_ms=*/1);
  const auto states = snapshot.AsNodeStates();
  Expect(states.size() == 2, "all states present");
  Expect(states[0].load.node_name == "node-a" &&
             states[1].load.node_name == "node-b",
         "name-sorted order");
  std::cout << "ok: network-snapshot-as-node-states-order\n";
}

void TestCaptureSavesAndReturns() {
  ScriptedSource source({MakeState("node-a", 0.1, 0.2, 0.3)});
  InMemorySnapshotStore store;
  const auto captured = naim::CaptureNetworkSnapshot(
      source, store, "ctrl-1", /*now_ms=*/777);
  Expect(store.save_count == 1, "exactly one save");
  Expect(store.saved.captured_at_ms == 777, "saved the collected snapshot");
  Expect(store.saved.controller_name == "ctrl-1", "saved origin");
  Expect(captured == store.saved,
         "returned view equals the stored view");
  std::cout << "ok: network-snapshot-capture-saves\n";
}

void TestCaptureSurvivesSaveFailure() {
  ScriptedSource source({MakeState("node-a", 0.1, 0.1, 0.1)});
  InMemorySnapshotStore store(/*fail=*/true);
  const auto captured = naim::CaptureNetworkSnapshot(
      source, store, "ctrl-1", /*now_ms=*/777);
  Expect(store.save_count == 1, "save attempted");
  Expect(captured.nodes.size() == 1 && captured.captured_at_ms == 777,
         "the in-memory view is returned regardless of the save failure");
  std::cout << "ok: network-snapshot-capture-survives-save-failure\n";
}
void TestCodecRoundTrip() {
  naim::NetworkSnapshot snapshot;
  snapshot.captured_at_ms = 42;
  snapshot.controller_name = "ctrl-1";
  snapshot.nodes["ctrl-1"] =
      MakeState("ctrl-1", 0.1, 0.2, 0.0, /*stale=*/true,
                naim::NodeSelectionAvailability::kOverloaded, "ctrl-1");
  snapshot.nodes["peer-1"] =
      MakeState("peer-1", 0.0, 0.0, 0.0, /*stale=*/true,
                naim::NodeSelectionAvailability::kUnknown, "peer-1");
  snapshot.nodes["peer-2"] =
      MakeState("peer-2", 0.9, 0.8, 0.7, /*stale=*/false,
                naim::NodeSelectionAvailability::kDraining, "peer-2");

  const auto payload = naim::SerializeNetworkSnapshot(snapshot);
  const auto parsed = naim::ParseNetworkSnapshot(payload);
  Expect(parsed.has_value(), "payload parses");
  Expect(*parsed == snapshot, "round-trip preserves the snapshot");
  Expect(payload.at("contract_version").get<int>() ==
             naim::kNetworkSnapshotContractVersion,
         "contract version on the wire");
  std::cout << "ok: network-snapshot-codec-round-trip\n";
}

// Machine capacity fields round-trip; a legacy payload without them parses
// as unknown (-1) rather than a misleading zero.
void TestSnapshotMachineCapacity() {
  naim::NetworkSnapshot snapshot;
  snapshot.captured_at_ms = 7;
  snapshot.controller_name = "ctrl-1";
  auto state = MakeState("ctrl-1", 0.1, 0.0, 0.1, /*stale=*/false,
                         naim::NodeSelectionAvailability::kAvailable,
                         "ctrl-1");
  state.machine_count = 3;
  state.idle_machine_count = 1;
  snapshot.nodes["ctrl-1"] = state;
  const auto parsed =
      naim::ParseNetworkSnapshot(naim::SerializeNetworkSnapshot(snapshot));
  Expect(parsed.has_value(), "payload parses");
  Expect(*parsed == snapshot, "machine capacity round-trips");

  auto legacy = naim::SerializeNetworkSnapshot(snapshot);
  for (auto& node : legacy["nodes"]) {
    node.erase("machine_count");
    node.erase("idle_machine_count");
  }
  const auto legacy_parsed = naim::ParseNetworkSnapshot(legacy);
  Expect(legacy_parsed.has_value(), "legacy payload parses");
  Expect(legacy_parsed->nodes.at("ctrl-1").machine_count == -1,
         "absent machine_count stays unknown");
  Expect(legacy_parsed->nodes.at("ctrl-1").idle_machine_count == -1,
         "absent idle count stays unknown");
  std::cout << "ok: network-snapshot-machine-capacity\n";
}

void TestParseMalformed() {
  Expect(!naim::ParseNetworkSnapshot(nlohmann::json(123)).has_value(),
         "non-object rejected");
  Expect(!naim::ParseNetworkSnapshot(nlohmann::json::array()).has_value(),
         "array rejected");

  naim::NetworkSnapshot base;
  base.captured_at_ms = 5;
  base.controller_name = "ctrl-1";
  auto payload = naim::SerializeNetworkSnapshot(base);

  payload["contract_version"] = 99;
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "unsupported contract version rejected");

  payload = naim::SerializeNetworkSnapshot(base);
  payload["captured_at_ms"] = -1;
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "negative capture time rejected");
  payload = naim::SerializeNetworkSnapshot(base);
  payload["captured_at_ms"] = "soon";
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "non-numeric capture time rejected");
  payload = naim::SerializeNetworkSnapshot(base);
  payload.erase("controller_name");
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "missing controller name rejected");
  payload = naim::SerializeNetworkSnapshot(base);
  payload["nodes"] = "not-an-array";
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "non-array nodes rejected");

  // Node element problems.
  payload = naim::SerializeNetworkSnapshot(base);
  payload["nodes"] = nlohmann::json::array({
      nlohmann::json{{"node_name", "node-a"}, {"cpu", "busy"}},
  });
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "non-numeric load rejected");
  payload = naim::SerializeNetworkSnapshot(base);
  payload["nodes"] = nlohmann::json::array({
      nlohmann::json{{"node_name", ""}},
  });
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "empty node name rejected");
  payload = naim::SerializeNetworkSnapshot(base);
  payload["nodes"] = nlohmann::json::array({
      nlohmann::json{{"node_name", "node-a"}, {"stale", "yes"}},
  });
  Expect(!naim::ParseNetworkSnapshot(payload).has_value(),
         "non-boolean stale rejected");

  // Unknown availability degrades to kUnknown (not a rejection).
  payload = naim::SerializeNetworkSnapshot(base);
  payload["nodes"] = nlohmann::json::array({
      nlohmann::json{{"node_name", "node-a"}, {"availability", "hibernating"}},
  });
  const auto degraded = naim::ParseNetworkSnapshot(payload);
  Expect(degraded.has_value(), "unknown availability accepted");
  Expect(degraded->nodes.at("node-a").availability ==
             naim::NodeSelectionAvailability::kUnknown,
         "unknown availability degrades to kUnknown");

  // Duplicate node names on the wire: first occurrence wins.
  payload = naim::SerializeNetworkSnapshot(base);
  payload["nodes"] = nlohmann::json::array({
      nlohmann::json{{"node_name", "node-a"}, {"cpu", 0.1}},
      nlohmann::json{{"node_name", "node-a"}, {"cpu", 0.9}},
  });
  const auto duplicates = naim::ParseNetworkSnapshot(payload);
  Expect(duplicates.has_value() && duplicates->nodes.size() == 1 &&
             duplicates->nodes.at("node-a").load.cpu == 0.1,
         "duplicate wire names: first wins");
  std::cout << "ok: network-snapshot-codec-malformed\n";
}

void TestSnapshotFeedsSelector() {
  // The goal contract: a collected snapshot is the direct input of
  // INodeSelector::Select.
  naim::NetworkSnapshot snapshot;
  snapshot.captured_at_ms = 100000;
  snapshot.controller_name = "ctrl-1";
  snapshot.nodes["ctrl-1"] = MakeState(
      "ctrl-1", 0.1, 0.1, 0.1, /*stale=*/false,
      naim::NodeSelectionAvailability::kAvailable, "ctrl-1");
  snapshot.nodes["peer-1"] = MakeState(
      "peer-1", 0.9, 0.9, 0.9, /*stale=*/false,
      naim::NodeSelectionAvailability::kAvailable, "peer-1");
  snapshot.nodes["peer-2"] = MakeState(
      "peer-2", 0.0, 0.0, 0.0, /*stale=*/true,
      naim::NodeSelectionAvailability::kUnknown, "peer-2");

  const naim::LeastLoadedNodeSelector selector;
  const auto selection =
      selector.Select(naim::NodeSelectionRequest{}, snapshot.AsNodeStates());
  Expect(selection.outcome == naim::NodeSelectionOutcome::kSelected,
         "a snapshot yields a selection outcome");
  Expect(selection.selected_node.has_value() &&
             *selection.selected_node == "ctrl-1",
         "the least-loaded fresh node is selected; stale/unknown never");
  Expect(selection.candidates.size() == 3, "every node ranked exactly once");
  std::cout << "ok: network-snapshot-feeds-selector\n";
}

}  // namespace

int network_snapshot_tests() {
  TestCollectDedupesAndIgnoresEmptyNames();
  TestCollectStampsOriginAndTime();
  TestAsNodeStatesDeterministicOrder();
  TestCaptureSavesAndReturns();
  TestCaptureSurvivesSaveFailure();
  TestCodecRoundTrip();
  TestParseMalformed();
  TestSnapshotFeedsSelector();
  TestSnapshotMachineCapacity();
  return 0;
}