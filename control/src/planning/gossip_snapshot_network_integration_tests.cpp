// Integration test: GossipNetworkSnapshotSource over a large, sparsely
// connected (randomly-wired) controller network, in an ACCELERATED run.
//
// Every controller is a real GossipService + ControllerStore +
// GossipNetworkSnapshotSource. Controllers are wired to a sparse random graph
// (each reaches only its graph neighbours), so the gossip view must spread
// across the whole network. We drive RunRound() directly (no real sleep) and
// measure how many rounds the network needs to converge, then verify:
//   1. every controller's snapshot is the SAME (identical network view),
//   2. the network leader election is the SAME on every controller,
//   3. the leader is the least-loaded controller (at full convergence the
//      direct-connection count and GPU count are uniform, so the ranking
//      reduces to load).
//
// The comparison ignores the heartbeat timestamp and checks that every
// controller sees the same nodes, load, freshness, and availability.
#include <algorithm>
#include <array>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "naim/core/platform_compat.h"
#include "naim/planning/controller_gossip.h"
#include "naim/planning/network_leader_election.h"
#include "naim/planning/network_snapshot.h"
#include "naim/planning/node_selection.h"
#include "naim/planning/node_selection_config.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"
#include "naim/control/planning/controller_self_state.h"
#include "naim/control/planning/gossip_network_snapshot_source.h"
#include "naim/control/planning/gossip_service.h"
#include "naim/control/planning/network_leader_state.h"

namespace {

using naim::controller::BuildLocalControllerSelfState;
using naim::controller::GossipNetworkSnapshotSource;
using naim::controller::GossipService;
using naim::controller::NetworkLeaderState;
using naim::controller::kNetworkLeaderSettingKey;

// The convergence test evaluates each controller at the same fixed time,
// when all seeded host observations are fresh.
constexpr std::int64_t kMaxAgeMs = 600000;
constexpr double kOverloadThreshold = 0.5;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string SqlTimestamp(std::int64_t time_ms) {
  const auto stamp = static_cast<std::time_t>(time_ms / 1000);
  std::tm tm{};
  if (!naim::platform::GmTime(&stamp, &tm)) {
    throw std::runtime_error("failed to format the test timestamp");
  }
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
  return out.str();
}

std::string MakeTempDbPath(const std::string& name) {
  const auto directory =
      std::filesystem::temp_directory_path() / "naim-gossip-snapshot-sim";
  std::filesystem::create_directories(directory);
  return (directory / ("sim-" + name + ".sqlite")).string();
}

naim::CpuTelemetrySnapshot MakeCpu(std::uint64_t total_bytes,
                                   std::uint64_t available_bytes) {
  naim::CpuTelemetrySnapshot cpu;
  cpu.total_memory_bytes = total_bytes;
  cpu.available_memory_bytes = available_bytes;
  return cpu;
}

naim::GpuTelemetrySnapshot MakeGpu(
    const std::vector<std::pair<int, int>>& devices) {  // (total_mb, used_mb)
  naim::GpuTelemetrySnapshot gpu;
  int index = 0;
  for (const auto& [total_mb, used_mb] : devices) {
    naim::GpuDeviceTelemetry device;
    device.gpu_device = std::to_string(index++);
    device.total_vram_mb = total_mb;
    device.used_vram_mb = used_mb;
    gpu.devices.push_back(std::move(device));
  }
  return gpu;
}

naim::DiskTelemetrySnapshot MakeDisk(
    const std::vector<std::pair<std::uint64_t, std::uint64_t>>& items) {
  naim::DiskTelemetrySnapshot disk;
  int index = 0;
  for (const auto& [total_bytes, used_bytes] : items) {
    naim::DiskTelemetryRecord item;
    item.disk_name = "disk" + std::to_string(index++);
    item.total_bytes = total_bytes;
    item.used_bytes = used_bytes;
    disk.items.push_back(std::move(item));
  }
  return disk;
}

void RewindHeartbeat(const std::string& db_path, const std::string& node_name,
                     const std::string& heartbeat_at) {
  sqlite3* db = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK,
         "failed to open db for heartbeat rewind");
  char* error_message = nullptr;
  const int rc = sqlite3_exec(
      db,
      ("UPDATE host_observations SET heartbeat_at = '" + heartbeat_at +
       "' WHERE node_name = '" + node_name + "';")
          .c_str(),
      nullptr, nullptr, &error_message);
  Expect(rc == SQLITE_OK,
         std::string("heartbeat rewind failed: ") +
             (error_message ? error_message : "?"));
  sqlite3_free(error_message);
  sqlite3_close(db);
}

// Seed one host so the controller's aggregate self-load has the given
// dominant cpu (gpu/disk are 0) and the given heartbeat.
void SeedControllerLoad(const std::string& db_path, naim::ControllerStore& store,
                        const std::string& name, double cpu,
                        std::int64_t heartbeat_ms) {
  naim::HostObservation observation;
  observation.node_name = name;
  observation.plane_name = "sim-plane";
  observation.status = naim::HostObservationStatus::Applied;
  observation.cpu_telemetry_json = naim::SerializeCpuTelemetryJson(
      MakeCpu(1000, (std::uint64_t)(1000 * (1.0 - cpu))));
  observation.gpu_telemetry_json =
      naim::SerializeGpuTelemetryJson(MakeGpu({{1000, 0}}));
  observation.disk_telemetry_json =
      naim::SerializeDiskTelemetryJson(MakeDisk({{1000, 0}}));
  store.UpsertHostObservation(observation);
  RewindHeartbeat(db_path, name, SqlTimestamp(heartbeat_ms));
}

void TestControllerCapacityExcludesStaleHosts() {
  constexpr std::int64_t kNow = 1700000000000;
  constexpr std::int64_t kFreshHeartbeat = kNow - kMaxAgeMs;
  const auto db_path = MakeTempDbPath("stale-hosts");
  std::filesystem::remove(db_path);
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    SeedControllerLoad(db_path, store, "fresh", 0.25, kFreshHeartbeat);
    SeedControllerLoad(db_path, store, "stale", 0.90, kFreshHeartbeat - 1000);

    const auto mixed = BuildLocalControllerSelfState(
        store, "controller", kNow, kMaxAgeMs, kOverloadThreshold);
    Expect(!mixed.load.stale && mixed.load.observed_at_ms == kFreshHeartbeat,
           "the fresh host determines the report timestamp");
    Expect(mixed.load.cpu == 0.25 &&
               mixed.availability == naim::NodeSelectionAvailability::kAvailable,
           "the stale host does not change the aggregate load or availability");
    Expect(mixed.machine_count == 1 && mixed.idle_machine_count == 1 &&
               mixed.gpu_count == 1 && mixed.memory_bytes == 1000,
           "only the fresh host contributes capacity");

    const auto expired = BuildLocalControllerSelfState(
        store, "controller", kNow + 1, kMaxAgeMs, kOverloadThreshold);
    Expect(expired.load.stale && expired.load.observed_at_ms == kFreshHeartbeat,
           "the stale report retains the last heartbeat");
    Expect(expired.load.max == 0.0 && expired.machine_count == 0 &&
               expired.idle_machine_count == 0 && expired.gpu_count == 0 &&
               expired.memory_bytes == 0,
           "a fleet with only stale observations has no reported capacity");
  }
  std::filesystem::remove(db_path);
  std::cout << "ok: gossip-controller-capacity-excludes-stale-hosts\n";
}

// A large, sparsely connected random graph: N nodes at random 2-D positions,
// each joined to its K nearest neighbours (avg degree ~K); random cross-
// component edges are then added until the graph is connected, so gossip can
// reach every controller. Deterministic for a fixed seed (only the gossip
// peer-picking randomness varies — which is exactly what we measure).
struct Topology {
  std::vector<std::string> names;
  std::vector<std::string> urls;
  std::vector<std::vector<int>> adjacency;
};

Topology MakeSparseTopology(int n, int k, unsigned seed) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  std::vector<std::pair<double, double>> pos(n);
  for (auto& p : pos) p = {unit(rng), unit(rng)};
  std::vector<std::set<int>> adj(n);
  for (int i = 0; i < n; ++i) {
    std::vector<std::pair<double, int>> dists;
    dists.reserve(n - 1);
    for (int j = 0; j < n; ++j) {
      if (j == i) continue;
      const double dx = pos[i].first - pos[j].first;
      const double dy = pos[i].second - pos[j].second;
      dists.push_back({dx * dx + dy * dy, j});
    }
    const int take = std::min(k, static_cast<int>(dists.size()));
    std::partial_sort(dists.begin(), dists.begin() + take, dists.end());
    for (int t = 0; t < take; ++t) {
      adj[i].insert(dists[t].second);
      adj[dists[t].second].insert(i);
    }
  }
  // Union-find: add random cross-component edges until the graph is connected.
  std::vector<int> parent(n);
  for (int i = 0; i < n; ++i) parent[i] = i;
  std::function<int(int)> find = [&](int x) {
    return parent[x] == x ? x : (parent[x] = find(parent[x]));
  };
  auto unite = [&](int a, int b) {
    a = find(a);
    b = find(b);
    if (a != b) parent[b] = a;
  };
  for (int i = 0; i < n; ++i)
    for (int j : adj[i]) unite(i, j);
  int components = 0;
  for (int i = 0; i < n; ++i)
    if (find(i) == i) ++components;
  while (components > 1) {
    const int a = static_cast<int>(rng() % n);
    const int b = static_cast<int>(rng() % n);
    if (a == b || adj[a].count(b)) continue;
    if (find(a) != find(b)) {
      adj[a].insert(b);
      adj[b].insert(a);
      unite(a, b);
      --components;
    }
  }
  Topology topo;
  topo.names.reserve(n);
  topo.urls.reserve(n);
  topo.adjacency.resize(n);
  for (int i = 0; i < n; ++i) {
    topo.names.push_back("ctrl-" + std::to_string(i));
    topo.urls.push_back("http://127.0.0.1:" + std::to_string(18100 + i));
    topo.adjacency[i].assign(adj[i].begin(), adj[i].end());
  }
  return topo;
}

// Operator bootstrap for a SPARSE network: a controller is seeded only with
// the controllers it can actually reach (its graph neighbours) as version-0
// zero-load placeholders; its own identity is recorded by the service each
// round. Gossip then spreads the real loads along the graph edges. (A fully-
// connected bootstrap would let each node pick from all N known controllers
// but reach only its ~K neighbours, which stalls convergence.)
naim::GossipView MakeNodeSeed(const Topology& topo, int i) {
  naim::GossipView view;
  for (int j : topo.adjacency[i]) {
    naim::GossipControllerState entry;
    entry.node_name = topo.names[j];
    entry.controller_url = topo.urls[j];
    entry.load.node_name = topo.names[j];
    entry.load.observed_at_ms = 0;
    entry.version = 0;
    view[topo.names[j]] = entry;
  }
  return view;
}

// One simulated controller: a real store + real gossip service + real
// snapshot source, wired into the sparse graph.
struct SimNode {
  std::string name;
  std::string db_path;
  naim::ControllerStore store;
  // The controller's self-state, computed once from its (fixed) telemetry: the
  // accelerated run re-reports the same state every round, so caching it avoids
  // a store read on every RunRound (the per-round cost was the bottleneck).
  naim::NodeState self_state;
  std::unique_ptr<GossipService> gossip;
  std::unique_ptr<GossipNetworkSnapshotSource> source;

  SimNode(const std::string& name, const std::string& url,
          const std::string& path, std::int64_t t_now, double cpu,
          std::shared_ptr<std::map<std::string, GossipService*>> route_table,
          const std::vector<std::string>& neighbor_urls,
          const naim::GossipView& seed)
      : name(name), db_path(path), store(path) {
    store.Initialize();
    SeedControllerLoad(db_path, store, name, cpu, t_now);
    // Cache the fixed telemetry so each gossip round can reuse the self-load.
    self_state =
        BuildLocalControllerSelfState(store, name, t_now, kMaxAgeMs,
                                      kOverloadThreshold);
    const auto self_load = [this]() -> naim::NodeState {
      return self_state;
    };
    const auto transport = [route_table, neighbor_urls](
                               const std::string& url,
                               const nlohmann::json& my_view) -> nlohmann::json {
      if (std::find(neighbor_urls.begin(), neighbor_urls.end(), url) ==
          neighbor_urls.end()) {
        return nlohmann::json::object();  // not a graph neighbour: unreachable
      }
      const auto it = route_table->find(url);
      if (it == route_table->end()) {
        return nlohmann::json::object();
      }
      return it->second->HandleExchange(my_view);
    };
    gossip = std::make_unique<GossipService>(name, url, transport, self_load,
                                             /*interval_ms=*/2000,
                                             /*peers_per_round=*/1, seed);
    naim::NodeSelectionPolicyConfig policy;
    policy.max_snapshot_age_ms = kMaxAgeMs;
    policy.overload_threshold = kOverloadThreshold;
    source = std::make_unique<GossipNetworkSnapshotSource>(store, name, *gossip,
                                                           policy);
  }
};
// name -> (cpu,gpu,disk,min,max): a cheap fingerprint of a node's view for
// the per-round convergence check (no NodeState build, no snapshot capture).
struct LoadSig {
  std::array<double, 5> v{};
  int direct = 0;
  int gpu = 0;
  bool operator==(const LoadSig& other) const {
    return v == other.v && direct == other.direct && gpu == other.gpu;
  }
};
std::map<std::string, LoadSig> ViewSignature(const naim::GossipView& view) {
  std::map<std::string, LoadSig> sig;
  for (const auto& [name, entry] : view) {
    sig[name] = LoadSig{{entry.load.cpu, entry.load.gpu, entry.load.disk,
                         entry.load.min, entry.load.max},
                        entry.direct_connections, entry.gpu_count};
  }
  return sig;
}
bool AllViewsIdentical(const std::vector<std::unique_ptr<SimNode>>& nodes) {
  const auto first = ViewSignature(nodes.front()->gossip->View());
  for (std::size_t i = 1; i < nodes.size(); ++i) {
    if (ViewSignature(nodes[i]->gossip->View()) != first) {
      return false;
    }
  }
  return true;
}
bool AllLoadsReal(const naim::GossipView& view) {
  if (view.empty()) {
    return false;
  }
  for (const auto& [name, entry] : view) {
    if (entry.load.observed_at_ms <= 0) {
      return false;
    }
  }
  return true;
}

// Canonicalise a snapshot for the cross-controller identity check: the header
// (owner + capture time) differs by design (each controller owns its own
// capture) and each controller stamps its self-report at its own instant, so
// the owner, captured_at_ms and observed_at_ms are normalised; the remaining
// node fields must be identical across every controller.
naim::NetworkSnapshot Canonicalize(const naim::NetworkSnapshot& snap) {
  auto s = snap;
  s.controller_name = "owner";
  s.captured_at_ms = 0;
  for (auto& [name, state] : s.nodes) {
    state.load.observed_at_ms = 0;
  }
  return s;
}

// Build a NodeState the way the snapshot source would (availability derived
// from the dominant load vs the 0.5 overload threshold) for the leader test.
naim::NodeState MakeLeaderTestState(const std::string& name, double load,
                                    std::int64_t now_ms) {
  naim::NodeState state;
  state.load.node_name = name;
  state.load.cpu = load;
  state.load.gpu = load;
  state.load.disk = load;
  state.load.min = load;
  state.load.max = load;
  state.load.observed_at_ms = now_ms;
  state.load.stale = false;
  state.availability = load > 0.5
                           ? naim::NodeSelectionAvailability::kOverloaded
                           : naim::NodeSelectionAvailability::kAvailable;
  return state;
}

// Leader persistence: the elected leader is written to the ControllerStore,
// reloaded on startup (no empty window), and only re-written when it changes.
void TestLeaderPersistence() {
  const auto db_path = MakeTempDbPath("leader-persist");
  naim::ControllerStore store(db_path);
  store.Initialize();

  NetworkLeaderState state("a");
  state.Load(store);
  Expect(!state.CurrentLeader().has_value(), "no leader before any reconcile");

  // Snapshot 1: a is overloaded, b is available+least-loaded -> b leads.
  naim::NetworkSnapshot snap1;
  snap1.captured_at_ms = 1000;
  snap1.controller_name = "a";
  snap1.nodes["a"] = MakeLeaderTestState("a", 0.9, 1000);
  snap1.nodes["b"] = MakeLeaderTestState("b", 0.1, 1000);
  const auto result1 = state.Reconcile(store, snap1);
  Expect(result1.leader == "b", "the least-loaded available controller leads");
  Expect(state.CurrentLeader() == "b", "the elected leader is recorded");
  Expect(!state.IsLocalLeader(), "a is not the leader");
  Expect(store.LoadControllerSetting(kNetworkLeaderSettingKey) == "b",
         "the leader is persisted to the store");

  // Startup reload: a fresh state on the same store reads the persisted leader
  // (no empty window), and b sees itself as the local leader.
  NetworkLeaderState reloaded("b");
  reloaded.Load(store);
  Expect(reloaded.CurrentLeader() == "b", "the persisted leader is reloaded");
  Expect(reloaded.IsLocalLeader(), "b reloaded as the local leader");

  // Reconcile on change: a becomes least-loaded -> leadership moves to a.
  naim::NetworkSnapshot snap2;
  snap2.captured_at_ms = 2000;
  snap2.controller_name = "a";
  snap2.nodes["a"] = MakeLeaderTestState("a", 0.05, 2000);  // now least-loaded
  snap2.nodes["b"] = MakeLeaderTestState("b", 0.6, 2000);   // now overloaded
  const auto result2 = state.Reconcile(store, snap2);
  Expect(result2.leader == "a", "leadership moves to the new least-loaded");
  Expect(state.CurrentLeader() == "a", "the leader moved to a");
  Expect(state.IsLocalLeader(), "a is now the local leader");
  Expect(store.LoadControllerSetting(kNetworkLeaderSettingKey) == "a",
         "the leadership change is persisted");

  // A no-change reconcile is idempotent (stable leader, no spurious rewrite).
  state.Reconcile(store, snap2);
  Expect(state.CurrentLeader() == "a", "the leader is stable on no-change");

  std::cout << "ok: network-leader-state-persistence\n";
  std::filesystem::remove(db_path);
}

void TestSparseNetworkConvergence() {
  // A large (64-controller) sparsely connected network (K=4 neighbours each,
  // ~O(N) edges total). peers_per_round stays at the live value (1) so the
  // rounds-to-converge figure maps directly onto the live 2s cadence.
  constexpr int kNodes = 64;
  constexpr int kNeighbors = 4;
  constexpr int kMaxRounds = 1200;
  constexpr std::int64_t kNow = 1700000000000;  // fixed election clock (ms)
  constexpr int kGossipIntervalMs = 2000;       // the live cadence

  const Topology topo = MakeSparseTopology(kNodes, kNeighbors, 0xC0FFEEu);
  long degree_sum = 0;
  int max_degree = 0;
  for (int i = 0; i < kNodes; ++i) {
    degree_sum += static_cast<long>(topo.adjacency[i].size());
    max_degree = std::max(max_degree,
                          static_cast<int>(topo.adjacency[i].size()));
  }
  std::cout << "  graph: nodes=" << kNodes
            << " avg_degree=" << (static_cast<double>(degree_sum) / kNodes)
            << " max_degree=" << max_degree << "\n";
  const auto route_table =
      std::make_shared<std::map<std::string, GossipService*>>();

  std::vector<std::unique_ptr<SimNode>> nodes;
  nodes.reserve(kNodes);
  for (int i = 0; i < kNodes; ++i) {
    std::vector<std::string> neighbor_urls;
    for (int j : topo.adjacency[i]) {
      neighbor_urls.push_back(topo.urls[j]);
    }
    const naim::GossipView seed = MakeNodeSeed(topo, i);
    const double cpu = (i + 1) / static_cast<double>(kNodes + 1);
    nodes.push_back(std::make_unique<SimNode>(
        topo.names[i], topo.urls[i], MakeTempDbPath(std::to_string(i)), kNow,
        cpu, route_table, neighbor_urls, seed));
    route_table->emplace(nodes.back()->gossip->Url(), nodes.back()->gossip.get());
  }

  // Accelerated gossip: drive RunRound() directly (no real sleep) until every
  // controller's view is identical and fully populated.
  int converged_round = -1;
  for (int round = 1; round <= kMaxRounds; ++round) {
    for (auto& node : nodes) {
      node->gossip->RunRound();
    }
    if (AllViewsIdentical(nodes) &&
        AllLoadsReal(nodes.front()->gossip->View())) {
      converged_round = round;
      break;
    }
  }
  if (converged_round == -1) {
    const auto v0 = nodes.front()->gossip->View();
    int real = 0;
    for (const auto& [name, entry] : v0) {
      if (entry.load.observed_at_ms > 0) ++real;
    }
    const auto sig0 = ViewSignature(v0);
    int matching = 0;
    for (const auto& node : nodes) {
      if (ViewSignature(node->gossip->View()) == sig0) ++matching;
    }
    std::cout << "  DIAG: node0_view_size=" << v0.size()
              << " node0_real_loads=" << real << " nodes_matching_node0="
              << matching << " cap=" << kMaxRounds << "\n";
  }
  Expect(converged_round != -1,
         "a large sparse network must converge within the round cap");

  // Full verification through the REAL snapshot source on every controller.
  std::vector<naim::NetworkSnapshot> snapshots(kNodes);
  for (int i = 0; i < kNodes; ++i) {
    snapshots[i] =
        naim::CollectNetworkSnapshot(*nodes[i]->source, nodes[i]->name, kNow);
  }
  std::cout << "  converged_in_rounds=" << converged_round << "\n";
  const auto ref = Canonicalize(snapshots[0]);
  for (int i = 0; i < kNodes; ++i) {
    Expect(snapshots[i].nodes.size() == static_cast<std::size_t>(kNodes),
           "every controller appears in each snapshot");
    const auto ci = Canonicalize(snapshots[i]);
    if (ref != ci) {
      for (const auto& [name, st0] : ref.nodes) {
        const auto it = ci.nodes.find(name);
        if (it == ci.nodes.end()) {
          std::cout << "  DIFF: node " << name << " missing in snapshot " << i
                    << "\n";
          break;
        }
        const auto& sti = it->second;
        if (st0.load.node_name != sti.load.node_name ||
            st0.load.cpu != sti.load.cpu || st0.load.gpu != sti.load.gpu ||
            st0.load.disk != sti.load.disk || st0.load.min != sti.load.min ||
            st0.load.max != sti.load.max || st0.load.stale != sti.load.stale ||
            st0.availability != sti.availability ||
            st0.controller_name != sti.controller_name) {
          std::cout << "  DIFF node=" << name << ":\n"
                    << "    ref : cpu=" << st0.load.cpu << " gpu="
                    << st0.load.gpu << " disk=" << st0.load.disk << " min="
                    << st0.load.min << " max=" << st0.load.max << " stale="
                    << st0.load.stale << " avail=" << (int)st0.availability
                    << " ctrl=" << st0.controller_name << " nn="
                    << st0.load.node_name << "\n"
                    << "    s" << i << " : cpu=" << sti.load.cpu << " gpu="
                    << sti.load.gpu << " disk=" << sti.load.disk << " min="
                    << sti.load.min << " max=" << sti.load.max << " stale="
                    << sti.load.stale << " avail=" << (int)sti.availability
                    << " ctrl=" << sti.controller_name << " nn="
                    << sti.load.node_name << "\n";
          break;
        }
      }
    }
    Expect(ref == ci,
           "the network view is identical on controller " + std::to_string(i));
  }

  // The same snapshot elects the same leader everywhere (uniform degree+gpu
  // at convergence, so the least-loaded controller leads).
  const auto leader0 = naim::ElectNetworkLeader(snapshots[0].AsNodeStates());
  Expect(leader0.leader.has_value(), "a leader is elected");
  for (int i = 1; i < kNodes; ++i) {
    const auto leader = naim::ElectNetworkLeader(snapshots[i].AsNodeStates());
    Expect(leader.leader == leader0.leader,
           "every controller elects the same leader");
  }
  Expect(*leader0.leader == topo.names[0], "the least-loaded controller leads");

  std::cout << "ok: gossip-snapshot-sparse-network-convergence\n";
  std::cout << "  controllers=" << kNodes << " neighbors=" << kNeighbors
            << " rounds_to_converge=" << converged_round << " (~"
            << (static_cast<long long>(converged_round) * kGossipIntervalMs) /
                   1000
            << "s at the live " << kGossipIntervalMs << "ms cadence)\n";

  for (auto& node : nodes) {
    std::filesystem::remove(node->db_path);
  }
}

}  // namespace

int gossip_snapshot_network_integration_tests() {
  TestControllerCapacityExcludesStaleHosts();
  TestLeaderPersistence();
  TestSparseNetworkConvergence();
  return 0;
}
