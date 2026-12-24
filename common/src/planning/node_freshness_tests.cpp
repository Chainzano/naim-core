#include "naim/planning/node_freshness.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

using naim::NodeFreshnessPolicy;
using naim::NodeLoadRegistry;
using naim::NodeLoadSnapshot;
using naim::NodeSnapshotState;

void TestClassification() {
  const NodeFreshnessPolicy policy{60000};
  const std::int64_t now = 1000000;

  Expect(naim::ClassifySnapshot(0, now, policy) == NodeSnapshotState::kUnknown,
         "missing timestamp is unknown");
  Expect(naim::ClassifySnapshot(-5, now, policy) ==
             NodeSnapshotState::kUnknown,
         "negative timestamp is unknown");
  Expect(naim::ClassifySnapshot(now - 59999, now, policy) ==
             NodeSnapshotState::kFresh,
         "age below max age is fresh");
  Expect(naim::ClassifySnapshot(now - 60000, now, policy) ==
             NodeSnapshotState::kFresh,
         "age exactly at max age is fresh");
  Expect(naim::ClassifySnapshot(now - 60001, now, policy) ==
             NodeSnapshotState::kStale,
         "age above max age is stale");
  Expect(naim::ClassifySnapshot(now + 30000, now, policy) ==
             NodeSnapshotState::kFresh,
         "future observed_at (clock skew) is fresh");
  std::cout << "ok: node-freshness-classification\n";
}

void TestRegistryMonotonicUpdate() {
  NodeLoadRegistry registry;

  NodeLoadSnapshot first;
  first.node_name = "node-a";
  first.cpu = 0.2;
  first.observed_at_ms = 1000;
  Expect(registry.Update("node-a", first), "first snapshot accepted");

  NodeLoadSnapshot older;
  older.node_name = "node-a";
  older.cpu = 0.9;
  older.observed_at_ms = 900;
  Expect(!registry.Update("node-a", older), "out-of-order frame rejected");

  NodeLoadSnapshot same;
  same.node_name = "node-a";
  same.cpu = 0.3;
  same.observed_at_ms = 1000;
  Expect(registry.Update("node-a", same), "same-observed_at frame accepted");

  NodeLoadSnapshot newer;
  newer.node_name = "node-a";
  newer.cpu = 0.4;
  newer.observed_at_ms = 2000;
  Expect(registry.Update("node-a", newer), "newer frame accepted");
  const auto stored = registry.Snapshot("node-a", 2000);
  Expect(stored.has_value(), "the stored snapshot is readable");
  Expect(stored->observed_at_ms == 2000,
         "the newer observed_at replaced the older one");
  Expect(stored->cpu == 0.4, "the newer load replaced the older one");

  Expect(!registry.Update("", newer), "empty node name rejected");
  std::cout << "ok: node-freshness-monotonic-update\n";
}

void TestRegistrySnapshotSemantics() {
  const std::int64_t now = 1000000;
  NodeLoadRegistry registry;

  Expect(!registry.Snapshot("node-missing", now).has_value(),
         "unknown node has no snapshot");

  NodeLoadSnapshot unclassified;
  unclassified.node_name = "node-unc";
  unclassified.cpu = 0.0;
  unclassified.observed_at_ms = 0;
  Expect(registry.Update("node-unc", unclassified),
         "unclassified snapshot stored");
  Expect(!registry.Snapshot("node-unc", now).has_value(),
         "unclassifiable snapshot is not a candidate");

  NodeLoadSnapshot fresh;
  fresh.node_name = "node-fresh";
  fresh.cpu = 0.1;
  fresh.observed_at_ms = now - 1000;
  Expect(registry.Update("node-fresh", fresh), "fresh snapshot stored");
  const auto fresh_view = registry.Snapshot("node-fresh", now);
  Expect(fresh_view.has_value(), "fresh snapshot returned");
  Expect(!fresh_view->stale, "fresh snapshot is not stale");

  const auto stale_view = registry.Snapshot("node-fresh", now + 61000);
  Expect(stale_view.has_value(), "stale snapshot still returned");
  Expect(stale_view->stale, "stale snapshot is flagged");
  std::cout << "ok: node-freshness-snapshot-semantics\n";
}

void TestRegistryAllSortedAndFlagged() {
  const std::int64_t now = 1000000;
  NodeLoadRegistry registry;

  NodeLoadSnapshot a;
  a.node_name = "node-a";
  a.cpu = 0.1;
  a.observed_at_ms = now - 100;
  NodeLoadSnapshot b;
  b.node_name = "node-b";
  b.cpu = 0.2;
  b.observed_at_ms = 0;  // unclassifiable -> marked stale
  registry.Update("node-b", b);
  registry.Update("node-a", a);

  const auto all = registry.All(now);
  Expect(all.size() == 2, "both nodes listed");
  Expect(all.front().node_name == "node-a" && all.back().node_name == "node-b",
         "sorted by node name");
  Expect(!all.front().stale, "fresh node not stale");
  Expect(all.back().stale, "unclassifiable node marked stale");
  std::cout << "ok: node-freshness-all-sorted\n";
}

}  // namespace

int node_freshness_tests() {
  TestClassification();
  TestRegistryMonotonicUpdate();
  TestRegistrySnapshotSemantics();
  TestRegistryAllSortedAndFlagged();
  return 0;
}
