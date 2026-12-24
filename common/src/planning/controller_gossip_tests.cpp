#include "naim/planning/controller_gossip.h"

#include <algorithm>
#include <cmath>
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

naim::GossipControllerState MakeEntry(const std::string& name, double cpu,
                                      double gpu, double disk,
                                      std::uint64_t version,
                                      std::int64_t observed_at_ms) {
  naim::GossipControllerState entry;
  entry.node_name = name;
  entry.controller_url = "http://ctl-" + name;
  entry.load.node_name = name;
  entry.load.cpu = cpu;
  entry.load.gpu = gpu;
  entry.load.disk = disk;
  entry.load.min = std::min({cpu, gpu, disk});
  entry.load.max = std::max({cpu, gpu, disk});
  entry.load.observed_at_ms = observed_at_ms;
  entry.version = version;
  return entry;
}

// Builds a GossipView keyed by each entry's node_name (avoids the map
// brace-init ambiguity with value-returning helpers).
naim::GossipView MakeView(std::vector<naim::GossipControllerState> entries) {
  naim::GossipView view;
  for (auto& entry : entries) {
    view[entry.node_name] = entry;
  }
  return view;
}

// A self NodeState whose load.node_name is `name` (the local identity).
naim::NodeState MakeSelf(const std::string& name, double cpu) {
  naim::NodeState state;
  state.load.node_name = name;
  state.load.cpu = cpu;
  state.load.gpu = 0.0;
  state.load.disk = 0.0;
  state.load.min = 0.0;
  state.load.max = cpu;
  state.load.observed_at_ms = 2000;
  state.availability = naim::NodeSelectionAvailability::kAvailable;
  state.controller_name = name;
  return state;
}

// Identical version AND timestamp: the deterministic field order decides,
// and the merge stays commutative (the winner never depends on arrival).
void TestMergeVersionTimestampTieIsDeterministic() {
  const auto a = MakeEntry("ctl", 0.1, 0.1, 0.1, 3, 1000);
  auto b = a;
  b.load.cpu = 0.5;
  b.load.min = 0.1;
  b.load.max = 0.5;
  const auto forward = naim::MergeGossipView(MakeView({a}), MakeView({b}));
  const auto backward = naim::MergeGossipView(MakeView({b}), MakeView({a}));
  Expect(forward.view == backward.view, "the tie merge is commutative");
  Expect(forward.view.at("ctl").load.cpu == 0.5,
         "the lexicographically greater state wins the tie");
  std::cout << "ok: gossip-merge-version-timestamp-tie\n";
}

// The additive capability fields round-trip; an older payload without them
// parses to the not-reported defaults.
void TestCodecCapabilityFields() {
  auto entry = MakeEntry("ctl", 0.2, 0.3, 0.4, 5, 1000);
  entry.platform = "linux-x64";
  entry.model = "llama-70b";
  entry.memory_bytes = 128LL * 1024 * 1024 * 1024;
  const auto parsed =
      naim::ParseGossipView(naim::SerializeGossipView(MakeView({entry})));
  Expect(parsed.has_value(), "the view parses");
  const auto& back = parsed->at("ctl");
  Expect(back.platform == "linux-x64" && back.model == "llama-70b" &&
             back.memory_bytes == entry.memory_bytes,
         "platform/model/memory_bytes round-trip");
  auto bare = naim::SerializeGossipView(MakeView({entry}));
  for (const char* field : {"platform", "model", "memory_bytes"}) {
    bare["controllers"][0].erase(field);
  }
  const auto old_peer = naim::ParseGossipView(bare);
  Expect(old_peer.has_value(), "an older payload still parses");
  const auto& legacy = old_peer->at("ctl");
  Expect(legacy.platform.empty() && legacy.model.empty() &&
             legacy.memory_bytes == 0,
         "missing capability fields default to not-reported");
  std::cout << "ok: gossip-codec-capability-fields\n";
}

// The higher version wins for the same node name.
void TestMergeHigherVersionWins() {
  naim::GossipView mine = MakeView({MakeEntry("a", 0.1, 0.1, 0.1, 5, 100)});
  naim::GossipView theirs = MakeView({MakeEntry("a", 0.9, 0.9, 0.9, 9, 500)});
  const auto result = naim::MergeGossipView(mine, theirs);
  Expect(result.view.size() == 1, "one node after merge");
  Expect(result.view.at("a").version == 9, "higher version wins");
  Expect(result.view.at("a").load.cpu == 0.9, "winner carries its load");
  Expect(result.max_version == 9, "max_version tracks the highest version");
  std::cout << "ok: gossip-merge-higher-version-wins\n";
}

// Equal versions break by the newer self-report (observed_at_ms).
void TestMergeVersionTieBreakByObservedAt() {
  naim::GossipView mine = MakeView({MakeEntry("a", 0.1, 0.1, 0.1, 7, 100)});
  naim::GossipView theirs = MakeView({MakeEntry("a", 0.2, 0.2, 0.2, 7, 900)});
  const auto result = naim::MergeGossipView(mine, theirs);
  Expect(result.view.at("a").load.observed_at_ms == 900,
         "tie on version -> newer self-report wins");
  std::cout << "ok: gossip-merge-tie-break-by-observed\n";
}

// merge(a,b) == merge(b,a) (commutative) and the union is carried.
void TestMergeCommutativeUnion() {
  naim::GossipView a = MakeView({MakeEntry("a", 0.1, 0.1, 0.1, 1, 100),
                                 MakeEntry("b", 0.2, 0.2, 0.2, 2, 200)});
  naim::GossipView b = MakeView({MakeEntry("b", 0.8, 0.8, 0.8, 9, 900),
                                 MakeEntry("c", 0.3, 0.3, 0.3, 3, 300)});
  const auto forward = naim::MergeGossipView(a, b);
  const auto backward = naim::MergeGossipView(b, a);
  Expect(forward.view == backward.view, "merge is commutative");
  Expect(forward.view.size() == 3, "union of all three controllers");
  Expect(forward.view.at("b").version == 9, "conflicting b resolves to v9");
  Expect(forward.view.at("a").version == 1, "uncontested a kept");
  Expect(forward.view.at("c").version == 3, "uncontested c kept");
  std::cout << "ok: gossip-merge-commutative-union\n";
}

// merge(a,a) == a (idempotent).
void TestMergeIdempotent() {
  naim::GossipView a = MakeView({MakeEntry("a", 0.1, 0.1, 0.1, 4, 400)});
  const auto result = naim::MergeGossipView(a, a);
  Expect(result.view == a, "merging a view with itself is a no-op");
  Expect(result.max_version == 4, "max_version unchanged");
  std::cout << "ok: gossip-merge-idempotent\n";
}

// The snapshot lists self first, then gossiped peers in name order; the
// gossiped echo of self is overridden by the local self state.
void TestSnapshotSelfFirstAndPeersSorted() {
  naim::GossipView view = MakeView({
      MakeEntry("self", 0.0, 0.0, 0.0, 1, 100),
      MakeEntry("ctl-b", 0.2, 0.2, 0.2, 2, 2000),
      MakeEntry("ctl-a", 0.3, 0.3, 0.3, 3, 2000),
  });
  const auto states =
      naim::GossipViewToNodeStates(view, MakeSelf("self", 0.1), 2000, 60000, 0.5);
  Expect(states.size() == 3, "self + two peers (self echo skipped)");
  Expect(states[0].load.node_name == "self", "self state is first");
  Expect(states[0].load.cpu == 0.1, "self uses its local (fresher) load");
  Expect(states[1].load.node_name == "ctl-a", "peers are name-sorted");
  Expect(states[2].load.node_name == "ctl-b", "peers are name-sorted (2)");
  std::cout << "ok: gossip-snapshot-self-first-peers-sorted\n";
}
// A fresh peer carries its load and is available; a stale peer still carries
// its load but is flagged stale; an unclassifiable peer is stale + kUnknown.
void TestSnapshotFreshnessAndAvailability() {
  const std::int64_t now = 100000;
  naim::GossipView view = MakeView({
      MakeEntry("fresh", 0.1, 0.1, 0.1, 1, 99000),  // 1s old -> fresh
      MakeEntry("stale", 0.1, 0.1, 0.1, 1, 10000),  // 90s old -> stale
      MakeEntry("unknown", 0.5, 0.5, 0.5, 1, 0),    // unclassifiable
  });
  const auto states =
      naim::GossipViewToNodeStates(view, MakeSelf("self", 0.1), now, 60000, 0.5);
  Expect(states.size() == 4, "self + three peers");
  for (const auto& state : states) {
    if (state.load.node_name == "fresh") {
      Expect(!state.load.stale, "fresh peer is not stale");
      Expect(state.availability == naim::NodeSelectionAvailability::kAvailable,
             "fresh peer is available");
    } else if (state.load.node_name == "stale") {
      Expect(state.load.stale, "stale peer is flagged stale");
      Expect(state.load.cpu == 0.1, "stale peer still carries its load");
    } else if (state.load.node_name == "unknown") {
      Expect(state.load.stale, "unclassifiable peer is stale");
      Expect(state.availability == naim::NodeSelectionAvailability::kUnknown,
             "unclassifiable peer has unknown availability");
      Expect(state.load.cpu == 0.0,
             "unclassifiable peer is not treated as load");
    }
  }
  std::cout << "ok: gossip-snapshot-freshness-availability\n";
}

// A peer whose dominant load meets the threshold is kOverloaded.
void TestSnapshotOverloadedPeer() {
  naim::GossipView view = MakeView({MakeEntry("hot", 0.9, 0.9, 0.9, 1, 1900)});
  const auto states =
      naim::GossipViewToNodeStates(view, MakeSelf("self", 0.1), 2000, 60000, 0.5);
  Expect(states.size() == 2, "self + one peer");
  Expect(states[1].load.node_name == "hot", "peer present");
  Expect(states[1].availability == naim::NodeSelectionAvailability::kOverloaded,
         "dominant load over threshold -> overloaded");
  std::cout << "ok: gossip-snapshot-overloaded\n";
}

// An empty view yields only the local self state.
void TestSnapshotEmptyView() {
  const auto states = naim::GossipViewToNodeStates(
      naim::GossipView{}, MakeSelf("self", 0.1), 2000, 60000, 0.5);
  Expect(states.size() == 1, "empty view -> only self");
  Expect(states[0].load.node_name == "self", "the sole state is self");
  std::cout << "ok: gossip-snapshot-empty-view\n";
}

// Serialize -> Parse round-trips the view (with min/max derived).
void TestCodecRoundTrip() {
  naim::GossipView view = MakeView({
      MakeEntry("ctl-a", 0.1, 0.3, 0.2, 5, 1234),
      MakeEntry("ctl-b", 0.8, 0.1, 0.5, 7, 5678),
  });
  const auto wire = naim::SerializeGossipView(view);
  const auto parsed = naim::ParseGossipView(wire);
  Expect(parsed.has_value(), "a serialized view parses back");
  Expect(parsed->size() == 2, "round-trip keeps both controllers");
  const auto& a = parsed->at("ctl-a");
  Expect(a.controller_url == "http://ctl-ctl-a", "url survives the round-trip");
  Expect(a.version == 5, "version survives the round-trip");
  Expect(a.load.cpu == 0.1 && a.load.gpu == 0.3 && a.load.disk == 0.2,
         "load dimensions survive the round-trip");
  Expect(a.load.observed_at_ms == 1234, "observed_at_ms survives the round-trip");
  Expect(a.load.min == 0.1 && a.load.max == 0.3, "min/max are re-derived");
  std::cout << "ok: gossip-codec-round-trip\n";
}

// Malformed or wrong-version input is rejected whole (nullopt, no throw).
void TestCodecRejectsMalformed() {
  Expect(!naim::ParseGossipView(nlohmann::json::array()).has_value(),
         "non-object input is rejected");
  Expect(!naim::ParseGossipView(
             nlohmann::json{{"protocol_version", 999},
                            {"controllers", nlohmann::json::array()}})
             .has_value(),
         "unsupported protocol version is rejected");
  Expect(!naim::ParseGossipView(
             nlohmann::json{{"controllers", nlohmann::json::array()}})
             .has_value(),
         "missing protocol_version is rejected");
  Expect(!naim::ParseGossipView(
             nlohmann::json{{"protocol_version", 1},
                            {"controllers",
                             nlohmann::json::array(
                                 {nlohmann::json{{"node_name", "x"}}})}})
             .has_value(),
         "an entry missing required fields is rejected");
  std::cout << "ok: gossip-codec-rejects-malformed\n";
}

// Untrusted load is re-sanitized on parse: out-of-range clamped to [0,1] and
// min/max re-derived.
void TestCodecSanitizesUntrustedLoad() {
  const nlohmann::json wire = {
      {"protocol_version", 1},
      {"controllers",
       nlohmann::json::array({
           {
               {"node_name", "bad"},
               {"controller_url", "http://bad"},
               {"version", 3},
               {"load",
                {{"cpu", 5.0}, {"gpu", -2.0}, {"disk", 0.4},
                 {"min", 0.0}, {"max", 1.0}, {"observed_at_ms", 100}}},
           },
       })},
  };
  const auto parsed = naim::ParseGossipView(wire);
  Expect(parsed.has_value(), "sanitizable input still parses");
  const auto& entry = parsed->at("bad");
  Expect(entry.load.cpu == 1.0, "cpu clamped to 1.0");
  Expect(entry.load.gpu == 0.0, "gpu clamped to 0.0");
  Expect(entry.load.disk == 0.4, "in-range disk kept");
  Expect(entry.load.min == 0.0 && entry.load.max == 1.0,
         "min/max re-derived from the sanitized dimensions");
  std::cout << "ok: gossip-codec-sanitizes-untrusted-load\n";
}

// A controller entry with an empty node_name is dropped; the rest survive.
void TestCodecDropsEmptyIdentity() {
  const nlohmann::json wire = {
      {"protocol_version", 1},
      {"controllers",
       nlohmann::json::array({
           {
               {"node_name", ""},
               {"controller_url", "http://anon"},
               {"version", 1},
               {"load",
                {{"cpu", 0.1}, {"gpu", 0.1}, {"disk", 0.1},
                 {"min", 0.1}, {"max", 0.1}, {"observed_at_ms", 100}}},
           },
           {
               {"node_name", "good"},
               {"controller_url", "http://good"},
               {"version", 1},
               {"load",
                {{"cpu", 0.2}, {"gpu", 0.2}, {"disk", 0.2},
                 {"min", 0.2}, {"max", 0.2}, {"observed_at_ms", 100}}},
           },
       })},
  };
  const auto parsed = naim::ParseGossipView(wire);
  Expect(parsed.has_value(), "a view with one bad entry still parses");
  Expect(parsed->size() == 1, "the empty-identity entry is dropped");
  Expect(parsed->count("good") == 1, "the good entry survives");
  std::cout << "ok: gossip-codec-drops-empty-identity\n";
}

// The default (no-op) bootstrap view is empty.
void TestSeedStubIsEmpty() {
  Expect(naim::SeedGossipView().empty(), "default seed is empty");
  std::cout << "ok: gossip-seed-stub-empty\n";
}

// The operator seed list ("name=url,name=url") parses into the initial view:
// entries carry the identity + endpoint and a zero placeholder load; empty,
// malformed (no "=") and empty-name tokens are skipped.
void TestParseSeed() {
  const auto view = naim::ParseGossipSeed("a=http://a:18080, b=http://b:18080");
  Expect(view.size() == 2, "two seeds are parsed");
  Expect(view.count("a") == 1 && view.at("a").controller_url == "http://a:18080",
         "seed 'a' carries its endpoint");
  Expect(view.count("b") == 1 && view.at("b").controller_url == "http://b:18080",
         "seed 'b' is trimmed and parsed");
  Expect(view.at("a").version == 0 && view.at("a").load.observed_at_ms == 0,
         "seed entries are zero placeholders");
  Expect(naim::ParseGossipSeed("").empty(), "empty input -> empty view");
  Expect(naim::ParseGossipSeed("garbage").empty(), "a token without '=' is skipped");
  Expect(naim::ParseGossipSeed("=http://x:1").empty(), "an empty name is skipped");
  std::cout << "ok: gossip-seed-parse\n";
}

}  // namespace

// Machine capacity fields round-trip; an older payload without them parses
// as the unknown sentinel (-1) instead of a misleading zero.
void TestMachineCapacityRoundTrip() {
  naim::GossipView view;
  naim::GossipControllerState entry;
  entry.node_name = "c1";
  entry.controller_url = "http://c1";
  entry.load.node_name = "c1";
  entry.load.observed_at_ms = 1000;
  entry.version = 1;
  entry.machine_count = 4;
  entry.idle_machine_count = 2;
  view["c1"] = entry;
  const auto parsed = naim::ParseGossipView(naim::SerializeGossipView(view));
  Expect(parsed.has_value(), "the view round-trips");
  Expect(parsed->at("c1").machine_count == 4, "machine_count round-trips");
  Expect(parsed->at("c1").idle_machine_count == 2,
         "idle_machine_count round-trips");

  auto legacy = naim::SerializeGossipView(view);
  for (auto& controller : legacy["controllers"]) {
    controller.erase("machine_count");
    controller.erase("idle_machine_count");
  }
  const auto legacy_parsed = naim::ParseGossipView(legacy);
  Expect(legacy_parsed.has_value(), "the legacy payload parses");
  Expect(legacy_parsed->at("c1").machine_count == -1,
         "absent machine_count stays unknown");
  Expect(legacy_parsed->at("c1").idle_machine_count == -1,
         "absent idle count stays unknown");
  std::cout << "ok: controller-gossip-machine-capacity\n";
}

int controller_gossip_tests() {
  {
    auto before = MakeView({MakeEntry("a", 0.1, 0.1, 0.1, 50, 100)});
    const auto restarted = MakeView({MakeEntry("a", 0.3, 0.3, 0.3, 1, 500)});
    Expect(naim::MergeGossipView(before, restarted).view.at("a").version == 1,
           "a recent observation must survive a version counter restart");
    for (int i = 0; i < 1024; ++i) {
      const auto name = std::to_string(i);
      before.emplace(name, MakeEntry(name, 0.1, 0.2, 0.3, 1, 100));
    }
    Expect(naim::MergeGossipView(before, restarted).view.size() <= 1024,
           "the combined view must stay bounded");
  }
  TestMergeHigherVersionWins();
  TestMergeVersionTieBreakByObservedAt();
  TestMergeCommutativeUnion();
  TestMergeIdempotent();
  TestSnapshotSelfFirstAndPeersSorted();
  TestSnapshotFreshnessAndAvailability();
  TestSnapshotOverloadedPeer();
  TestSnapshotEmptyView();
  TestCodecRoundTrip();
  TestCodecRejectsMalformed();
  TestCodecSanitizesUntrustedLoad();
  TestCodecDropsEmptyIdentity();
  TestSeedStubIsEmpty();
  TestParseSeed();
  TestMachineCapacityRoundTrip();
  TestMergeVersionTimestampTieIsDeterministic();
  TestCodecCapabilityFields();
  return 0;
}
