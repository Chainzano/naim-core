// Multi-controller test bench for node selection (phase 0).
//
// Simulates 2-3 controllers with fully scriptable per-node load snapshots
// and an injected clock. The bench produces plain NodeLoadSnapshot vectors;
// the future L2 selector (phase 2) will consume exactly these inputs. Until
// then a minimal least-loaded-fresh selector serves as the smoke consumer.

#include "naim/planning/node_freshness.h"
#include "naim/planning/node_load.h"

#include <algorithm>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class MockController {
 public:
  MockController(std::string name) : name_(std::move(name)) {}

  void SetNodeLoad(const std::string& node, double cpu, double gpu,
                   double disk, std::int64_t observed_at_ms) {
    naim::NodeLoadSnapshot snap;
    snap.node_name = node;
    snap.cpu = cpu;
    snap.gpu = gpu;
    snap.disk = disk;
    snap.min = std::min({cpu, gpu, disk});
    snap.max = std::max({cpu, gpu, disk});
    snap.observed_at_ms = observed_at_ms;
    nodes_[node] = std::move(snap);
  }

  // Makes the node's snapshot older than the default 60 s freshness window.
  void MakeNodeStale(const std::string& node, std::int64_t now_ms) {
    if (nodes_.count(node))
      nodes_[node].observed_at_ms = now_ms - 120000;
  }

  void ClearNodes() { nodes_.clear(); }

  std::vector<naim::NodeLoadSnapshot> Snapshots() const {
    std::vector<naim::NodeLoadSnapshot> out;
    out.reserve(nodes_.size());
    for (const auto& entry: nodes_)
      out.push_back(entry.second);
    return out;
  }

  const std::string& Name() const { return name_; }

 private:
  std::string name_;
  std::map<std::string, naim::NodeLoadSnapshot> nodes_;
};

class NodeSelectionBench {
 public:
  static constexpr std::int64_t kBaseNow = 1000000;

  NodeSelectionBench()
      : controllers_({MockController("ctl-east"),
                      MockController("ctl-west"),
                      MockController("ctl-south")}),
        now_ms_(kBaseNow) {}

  MockController* ControllerAt(std::size_t index) {
    return &controllers_.at(index);
  }

  std::int64_t Now() const { return now_ms_; }
  void AdvanceNow(std::int64_t ms) { now_ms_ += ms; }

  // Simulates loss of a controller: all of its snapshots disappear.
  void TakeControllerOffline(const std::string& name) {
    for (auto& controller: controllers_)
      if (controller.Name() == name)
        controller.ClearNodes();
  }

  // The input the future L2 selector will consume.
  std::vector<naim::NodeLoadSnapshot> AllSnapshots() const {
    std::vector<naim::NodeLoadSnapshot> all;
    for (const auto& controller: controllers_) {
      for (const auto& snap: controller.Snapshots())
        all.push_back(snap);
    }
    return all;
  }

 private:
  std::vector<MockController> controllers_;
  std::int64_t now_ms_;
};

// Minimal selector the bench is validated against: the least-loaded FRESH
// node by dominant load, ties broken by node name.
std::optional<std::string> SelectLeastLoadedFreshNode(
    const std::vector<naim::NodeLoadSnapshot>& snapshots,
    std::int64_t now_ms,
    const naim::NodeFreshnessPolicy& policy = naim::NodeFreshnessPolicy{}) {
  std::optional<std::string> best;
  double best_load = 0.0;
  for (const auto& snap: snapshots) {
    const auto state =
        naim::ClassifySnapshot(snap.observed_at_ms, now_ms, policy);
    if (state != naim::NodeSnapshotState::kFresh)
      continue;
    const double load = naim::DominantLoad(snap);
    if (!best.has_value() || load < best_load ||
        (load == best_load && snap.node_name < *best)) {
      best = snap.node_name;
      best_load = load;
    }
  }
  return best;
}

void TestLeastLoadedNodeWinsAcrossControllers() {
  NodeSelectionBench bench;
  bench.ControllerAt(0)->SetNodeLoad("node-east-1", 0.8, 0.9, 0.1, bench.Now());
  bench.ControllerAt(1)->SetNodeLoad("node-west-1", 0.2, 0.3, 0.4, bench.Now());
  bench.ControllerAt(2)->SetNodeLoad("node-south-1", 0.5, 0.5, 0.5, bench.Now());

  const auto winner =
      SelectLeastLoadedFreshNode(bench.AllSnapshots(), bench.Now());
  Expect(winner.has_value(), "a candidate exists");
  Expect(*winner == "node-west-1", "least-loaded node across controllers wins");
  std::cout << "ok: node-selection-bench-least-loaded\n";
}

void TestStaleNodeExcluded() {
  NodeSelectionBench bench;
  bench.ControllerAt(0)->SetNodeLoad("node-east-1", 0.8, 0.9, 0.1, bench.Now());
  bench.ControllerAt(1)->SetNodeLoad("node-west-1", 0.2, 0.3, 0.4, bench.Now());
  bench.ControllerAt(2)->SetNodeLoad("node-south-1", 0.5, 0.5, 0.5, bench.Now());

  // The least-loaded node goes stale: selection must skip it.
  bench.ControllerAt(1)->MakeNodeStale("node-west-1", bench.Now());
  const auto winner =
      SelectLeastLoadedFreshNode(bench.AllSnapshots(), bench.Now());
  Expect(winner.has_value(), "a candidate still exists");
  Expect(*winner == "node-south-1",
         "stale least-loaded node is excluded, next fresh node wins");
  std::cout << "ok: node-selection-bench-stale-excluded\n";
}

void TestAllStaleYieldsNoCandidate() {
  NodeSelectionBench bench;
  bench.ControllerAt(0)->SetNodeLoad("node-east-1", 0.1, 0.1, 0.1, bench.Now());
  bench.ControllerAt(1)->SetNodeLoad("node-west-1", 0.2, 0.2, 0.2, bench.Now());

  bench.AdvanceNow(120000);  // every snapshot is now older than 60 s
  const auto winner =
      SelectLeastLoadedFreshNode(bench.AllSnapshots(), bench.Now());
  Expect(!winner.has_value(),
         "no fresh snapshots -> no candidate (L2 must fall back to local)");
  std::cout << "ok: node-selection-bench-all-stale-no-candidate\n";
}

void TestDeterministicTieBreak() {
  NodeSelectionBench bench;
  bench.ControllerAt(0)->SetNodeLoad("node-zulu", 0.3, 0.4, 0.5, bench.Now());
  bench.ControllerAt(1)->SetNodeLoad("node-alpha", 0.3, 0.4, 0.5, bench.Now());

  const auto first =
      SelectLeastLoadedFreshNode(bench.AllSnapshots(), bench.Now());
  const auto second =
      SelectLeastLoadedFreshNode(bench.AllSnapshots(), bench.Now());
  Expect(first.has_value() && second.has_value(), "candidate exists");
  Expect(*first == *second, "selection is deterministic");
  Expect(*first == "node-alpha", "ties break by node name");
  std::cout << "ok: node-selection-bench-deterministic-tie-break\n";
}

void TestControllerLoss() {
  NodeSelectionBench bench;
  bench.ControllerAt(0)->SetNodeLoad("node-east-1", 0.8, 0.9, 0.1, bench.Now());
  bench.ControllerAt(1)->SetNodeLoad("node-west-1", 0.2, 0.3, 0.4, bench.Now());
  bench.ControllerAt(2)->SetNodeLoad("node-south-1", 0.5, 0.5, 0.5, bench.Now());

  bench.TakeControllerOffline("ctl-west");
  const auto snapshots = bench.AllSnapshots();
  Expect(snapshots.size() == 2, "offline controller contributes no snapshots");
  const auto winner = SelectLeastLoadedFreshNode(snapshots, bench.Now());
  Expect(winner.has_value() && *winner == "node-south-1",
         "selection degrades to the remaining controllers");
  std::cout << "ok: node-selection-bench-controller-loss\n";
}

void TestRegistryIntegration() {
  NodeSelectionBench bench;
  bench.ControllerAt(0)->SetNodeLoad("node-east-1", 0.8, 0.9, 0.1, bench.Now());
  bench.ControllerAt(1)->SetNodeLoad("node-west-1", 0.2, 0.3, 0.4, bench.Now());
  bench.ControllerAt(2)->SetNodeLoad("node-south-1", 0.5, 0.5, 0.5, bench.Now());

  // The same bench snapshots flow through the freshness registry: selection
  // over the registry must agree with selection over the raw snapshots.
  naim::NodeLoadRegistry registry;
  for (const auto& snap: bench.AllSnapshots())
    Expect(registry.Update(snap.node_name, snap), "registry accepts snapshot");
  const auto registry_view = registry.All(bench.Now());
  const auto raw_winner =
      SelectLeastLoadedFreshNode(bench.AllSnapshots(), bench.Now());
  const auto registry_winner =
      SelectLeastLoadedFreshNode(registry_view, bench.Now());
  Expect(raw_winner.has_value() && registry_winner.has_value(),
         "both views have a candidate");
  Expect(*raw_winner == *registry_winner,
         "registry view agrees with raw snapshot view");
  std::cout << "ok: node-selection-bench-registry-integration\n";
}

}  // namespace

int node_selection_bench_tests() {
  TestLeastLoadedNodeWinsAcrossControllers();
  TestStaleNodeExcluded();
  TestAllStaleYieldsNoCandidate();
  TestDeterministicTieBreak();
  TestControllerLoss();
  TestRegistryIntegration();
  return 0;
}
