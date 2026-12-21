#include "naim/api/delegation/gossip_http_route_handler.h"
#include "naim/control/planning/gossip_network_snapshot_source.h"
#include "naim/control/planning/gossip_service.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/http/controller_http_types.h"
#include "naim/planning/controller_gossip.h"
#include "naim/planning/network_leader_election.h"
#include "naim/state/sqlite_store.h"

namespace {

using naim::controller::GossipService;
using naim::controller::GossipHttpRouteHandler;
using naim::HttpRequest;
using naim::controller::RoutedRequest;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::NodeLoadSnapshot MakeLoad(const std::string& name, double cpu,
                                std::int64_t observed_at_ms) {
  naim::NodeLoadSnapshot load;
  load.node_name = name;
  load.cpu = cpu;
  load.gpu = 0.0;
  load.disk = 0.0;
  load.min = 0.0;
  load.max = cpu;
  load.observed_at_ms = observed_at_ms;
  return load;
}

naim::NodeState MakeSelfState(const std::string& name, double cpu,
                              std::int64_t observed_at_ms) {
  naim::NodeState state;
  state.load.node_name = name;
  state.load.cpu = cpu;
  state.load.gpu = 0.0;
  state.load.disk = 0.0;
  state.load.min = 0.0;
  state.load.max = cpu;
  state.load.observed_at_ms = observed_at_ms;
  state.availability = naim::NodeSelectionAvailability::kAvailable;
  state.controller_name = name;
  return state;
}

std::map<std::string, double> CpuByName(const naim::GossipView& view) {
  std::map<std::string, double> by_name;
  for (const auto& [name, entry] : view) {
    by_name[name] = entry.load.cpu;
  }
  return by_name;
}

struct Net {
  std::shared_ptr<GossipService> a, b, c;
};

// Routes a push to the peer whose URL matches (its HandleExchange); an
// unknown / self URL yields a non-view (the round skips it).
GossipService::Transport MakeTransport(std::shared_ptr<Net> net,
                                       const std::string& self_url) {
  return [net, self_url](const std::string& url, const nlohmann::json& my_view)
             -> nlohmann::json {
    if (url == self_url) {
      return nlohmann::json::object();
    }
    for (auto* node : {net->a.get(), net->b.get(), net->c.get()}) {
      if (node != nullptr && node->Url() == url) {
        return node->HandleExchange(my_view);
      }
    }
    return nlohmann::json::object();
  };
}

// The operator-configured bootstrap: every controller knows all URLs, so
// gossip can spread (loads start at 0 / version 0 and are overwritten by each
// node's own self-report).
naim::GossipView MakeBootstrap() {
  naim::GossipView view;
  for (const auto& [name, url] : {
           std::pair<std::string, std::string>("A", "url-a"),
           std::pair<std::string, std::string>("B", "url-b"),
           std::pair<std::string, std::string>("C", "url-c"),
       }) {
    naim::GossipControllerState entry;
    entry.node_name = name;
    entry.controller_url = url;
    entry.load = MakeLoad(name, 0.0, 0);
    entry.version = 0;
    view[entry.node_name] = entry;
  }
  return view;
}

// Builds the 3-node network; each node self-reports a distinct load.
std::shared_ptr<Net> BuildNet(const std::int64_t t0) {
  auto net = std::make_shared<Net>();
  net->a = std::make_shared<GossipService>(
      "A", "url-a", MakeTransport(net, "url-a"),
      [t0]() { return MakeSelfState("A", 0.1, t0); }, 1000, 3, MakeBootstrap());
  net->b = std::make_shared<GossipService>(
      "B", "url-b", MakeTransport(net, "url-b"),
      [t0]() { return MakeSelfState("B", 0.5, t0); }, 1000, 3, MakeBootstrap());
  net->c = std::make_shared<GossipService>(
      "C", "url-c", MakeTransport(net, "url-c"),
      [t0]() { return MakeSelfState("C", 0.3, t0); }, 1000, 3, MakeBootstrap());
  return net;
}

// After a few rounds every node agrees on the controller set and each
// controller's load — the snapshot input the leader election relies on.
void TestConvergence() {
  const std::int64_t t0 = 100000;
  auto net = BuildNet(t0);
  for (int i = 0; i < 5; ++i) {
    net->a->RunRound();
    net->b->RunRound();
    net->c->RunRound();
  }
  const auto a = CpuByName(net->a->View());
  const auto b = CpuByName(net->b->View());
  const auto c = CpuByName(net->c->View());
  Expect(a == b && b == c, "all three nodes converge to the same load view");
  Expect(a.size() == 3, "every node knows all three controllers");
  Expect(a.at("A") == 0.1, "A's load (0.1) is known everywhere");
  Expect(a.at("B") == 0.5, "B's load (0.5) is known everywhere");
  Expect(a.at("C") == 0.3, "C's load (0.3) is known everywhere");
  std::cout << "ok: gossip-service-convergence\n";
}

// The end-to-end property: gossip -> snapshot -> deterministic election yields
// the SAME leader on every node.
void TestLeaderConvergence() {
  const std::int64_t t0 = 100000;
  auto net = BuildNet(t0);
  for (int i = 0; i < 5; ++i) {
    net->a->RunRound();
    net->b->RunRound();
    net->c->RunRound();
  }
  const auto leader_a = naim::ElectNetworkLeader(naim::GossipViewToNodeStates(
      net->a->View(), MakeSelfState("A", 0.1, t0), t0, 60000, 0.5));
  const auto leader_b = naim::ElectNetworkLeader(naim::GossipViewToNodeStates(
      net->b->View(), MakeSelfState("B", 0.5, t0), t0, 60000, 0.5));
  const auto leader_c = naim::ElectNetworkLeader(naim::GossipViewToNodeStates(
      net->c->View(), MakeSelfState("C", 0.3, t0), t0, 60000, 0.5));
  Expect(leader_a.leader.has_value(), "a leader is elected");
  Expect(leader_a.leader == leader_b.leader && leader_b.leader == leader_c.leader,
         "every node elects the same leader");
  Expect(*leader_a.leader == "A", "the least-loaded controller (A) leads");
  std::cout << "ok: gossip-service-leader-convergence\n";
}
// The server side (HandleExchange) merges the incoming view into the local
// view and returns the merged view.
void TestHandleExchangeMerges() {
  const std::int64_t t0 = 100000;
  GossipService node("self", "url-self", {}, {}, 1000, 3);  // empty seed
  naim::GossipView remote;
  naim::GossipControllerState e1;
  e1.node_name = "p1";
  e1.controller_url = "url-p1";
  e1.load = MakeLoad("p1", 0.2, t0);
  e1.version = 5;
  remote["p1"] = e1;
  naim::GossipControllerState e2;
  e2.node_name = "p2";
  e2.controller_url = "url-p2";
  e2.load = MakeLoad("p2", 0.4, t0);
  e2.version = 6;
  remote["p2"] = e2;

  const auto reply = node.HandleExchange(naim::SerializeGossipView(remote));
  const auto reply_view = naim::ParseGossipView(reply);
  Expect(reply_view.has_value(), "the reply is a well-formed view");
  Expect(reply_view->count("p1") == 1 && reply_view->count("p2") == 1,
         "the reply carries the merged peers");
  Expect(node.View().count("p1") == 1 && node.View().count("p2") == 1,
         "the local view absorbed the incoming peers");
  Expect(node.View().at("p2").version == 6, "the higher remote version is kept");
  std::cout << "ok: gossip-service-handle-exchange-merges\n";
}

// Without a seed (and no peer contacting it) a node knows only itself; the
// seed is what lets an isolated node reach the network.
void TestSeedEnablesBootstrap() {
  const std::int64_t t0 = 100000;
  // No reachable peer (the transport never routes anywhere).
  GossipService isolated(
      "self", "url-self",
      [](const std::string&, const nlohmann::json&) {
        return nlohmann::json::object();
      },
      [t0]() { return MakeSelfState("self", 0.1, t0); }, 1000, 3);  // empty seed
  isolated.RunRound();
  Expect(isolated.View().size() == 1, "an isolated node knows only itself");
  Expect(isolated.View().count("self") == 1, "it knows its own identity");
  std::cout << "ok: gossip-service-seed-enables-bootstrap\n";
}

// The gossip snapshot source's universe is self + the gossiped controllers
// (not the host-local peer links).
void TestSnapshotSourceUniverse() {
  const std::int64_t t0 = 100000;
  const auto db_path =
      std::filesystem::temp_directory_path() / "naim-gossip-snapshot-test.db";
  std::filesystem::remove(db_path);
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::GossipView seed;
  naim::GossipControllerState e1;
  e1.node_name = "peer-a";
  e1.controller_url = "url-peer-a";
  e1.load = MakeLoad("peer-a", 0.2, t0);
  e1.version = 1;
  seed["peer-a"] = e1;
  naim::GossipControllerState e2;
  e2.node_name = "peer-b";
  e2.controller_url = "url-peer-b";
  e2.load = MakeLoad("peer-b", 0.4, t0);
  e2.version = 2;
  seed["peer-b"] = e2;

  GossipService gossip("ctrl-1", "url-ctrl-1", {}, {}, 1000, 3, seed);
  naim::controller::GossipNetworkSnapshotSource source(store, "ctrl-1", gossip);
  const auto states = source.CurrentNodeStates(t0);

  bool has_self = false, has_a = false, has_b = false;
  for (const auto& state : states) {
    if (state.load.node_name == "ctrl-1") has_self = true;
    if (state.load.node_name == "peer-a") has_a = true;
    if (state.load.node_name == "peer-b") has_b = true;
  }
  Expect(states.size() == 3, "the universe is self + the two gossiped peers");
  Expect(has_self && has_a && has_b, "self and both gossiped peers are present");
  std::filesystem::remove(db_path);
  std::cout << "ok: gossip-service-snapshot-universe\n";
}

// The HTTP endpoint: POST /api/v1/gossip/exchange merges the remote view into
// the local service and replies with the merged view; other paths are not
// handled and a non-POST method is rejected.
void TestGossipHttpRouteHandler() {
  const std::int64_t t0 = 100000;
  naim::GossipView seed;
  naim::GossipControllerState e;
  e.node_name = "peer-x";
  e.controller_url = "url-x";
  e.load = MakeLoad("peer-x", 0.2, t0);
  e.version = 1;
  seed["peer-x"] = e;
  GossipService gossip("self", "url-self", {}, {}, 1000, 3, seed);
  GossipHttpRouteHandler handler(&gossip);

  HttpRequest other;
  other.method = "POST";
  other.path = "/api/v1/other";
  Expect(!handler.TryHandle("db", "art", RoutedRequest(other)).has_value(),
         "a non-matching path is not handled");

  HttpRequest get;
  get.method = "GET";
  get.path = "/api/v1/gossip/exchange";
  const auto get_resp = handler.TryHandle("db", "art", RoutedRequest(get));
  Expect(get_resp.has_value() && get_resp->status_code == 405,
         "GET is rejected with 405");

  naim::GossipView remote;
  naim::GossipControllerState r;
  r.node_name = "peer-y";
  r.controller_url = "url-y";
  r.load = MakeLoad("peer-y", 0.4, t0);
  r.version = 2;
  remote["peer-y"] = r;
  HttpRequest post;
  post.method = "POST";
  post.path = "/api/v1/gossip/exchange";
  post.body = naim::SerializeGossipView(remote).dump();
  const auto resp = handler.TryHandle("db", "art", RoutedRequest(post));
  Expect(resp.has_value() && resp->status_code == 200, "POST returns 200");
  const auto reply_view = naim::ParseGossipView(nlohmann::json::parse(resp->body));
  Expect(reply_view.has_value() && reply_view->count("peer-y") == 1 &&
             reply_view->count("peer-x") == 1,
         "the reply carries both the remote and the seeded peer");
  Expect(gossip.View().count("peer-y") == 1,
         "the local view absorbed the remote peer");
  std::cout << "ok: gossip-service-http-route-handler\n";
}

}  // namespace

int gossip_service_tests() {
  TestConvergence();
  TestLeaderConvergence();
  TestHandleExchangeMerges();
  TestSeedEnablesBootstrap();
  TestSnapshotSourceUniverse();
  TestGossipHttpRouteHandler();
  return 0;
}
