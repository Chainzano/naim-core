// Test the signed planning channel and the in-process delegation flow.
// The leader can prefer a target among already approved peers.
#include "naim/control/delegation/leader_pairing.h"

#include "naim/api/delegation/controller_connector_service.h"
#include "naim/api/delegation/leader_route.h"
#include "naim/api/delegation/planning_channel.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/delegation/task_delegation.h"

#include "naim/planning/controller_gossip.h"
#include "naim/planning/delegation_target.h"
#include "naim/planning/node_selection.h"
#include "naim/state/sqlite_store.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using naim::HttpRequest;
using naim::controller::RoutedRequest;

namespace {

using Json = nlohmann::json;
namespace Controller = naim::controller;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Fixed clock for the route handlers / snapshot source (freshness gate); the
// task delegations keep their own real clocks (the capabilities window is
// relative to each side's own clock).
constexpr std::int64_t kNow = 1000000;

std::int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::filesystem::path PrepareDb(const std::string& name) {
  const auto path = std::filesystem::temp_directory_path() /
                    ("naim-leader-api-" + name + ".db");
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return path;
}

naim::GossipView MakeSeed() {
  naim::GossipView view;
  const auto add = [&](const std::string& name, const std::string& url,
                       double load, int gpu_count, int direct) {
    naim::GossipControllerState state;
    state.node_name = name;
    state.controller_url = url;
    state.load.node_name = name;
    state.load.cpu = load;
    state.load.gpu = 0.0;
    state.load.disk = load;
    state.load.min = load;
    state.load.max = load;
    state.load.observed_at_ms = kNow;
    state.version = 1;
    state.gpu_count = gpu_count;
    state.direct_connections = direct;
    view[name] = state;
  };
  // leader is the best-connected controller; follower is full (busy) and
  // CPU-only; target is the freest GPU controller.
  add("leader", "http://leader", 0.2, 0, 2);
  add("follower", "http://follower", 0.9, 0, 1);
  add("target", "http://target", 0.3, 2, 1);
  return view;
}

naim::NodeState MakeNode(const std::string& name, double load, int gpu_count,
                         int direct) {
  naim::NodeState node;
  node.load.node_name = name;
  node.load.cpu = load;
  node.load.gpu = 0.0;
  node.load.disk = load;
  node.load.min = load;
  node.load.max = load;
  node.load.observed_at_ms = kNow;
  node.availability = naim::NodeSelectionAvailability::kAvailable;
  node.controller_name = name;
  node.gpu_count = gpu_count;
  node.direct_connections = direct;
  return node;
}

naim::NetworkSnapshot MakeSnapshot() {
  naim::NetworkSnapshot snapshot;
  snapshot.captured_at_ms = kNow;
  snapshot.controller_name = "leader";
  snapshot.nodes["leader"] = MakeNode("leader", 0.2, 0, 2);
  snapshot.nodes["follower"] = MakeNode("follower", 0.9, 0, 1);
  snapshot.nodes["target"] = MakeNode("target", 0.3, 2, 1);
  return snapshot;
}

}  // namespace

namespace {

using Send = std::function<Json(const std::string&, const std::string&,
                                const Json&)>;

// One controller process: store + gossip + snapshot source + leader state +
// the pre-auth route handler + its own task delegation.
struct NodeProcess {
  std::string name;
  std::string url;
  std::filesystem::path db;
  std::unique_ptr<naim::ControllerStore> store;
  std::unique_ptr<Controller::GossipService> gossip;
  std::unique_ptr<Controller::GossipNetworkSnapshotSource> source;
  std::unique_ptr<Controller::NetworkLeaderState> leader;
  std::unique_ptr<Controller::DelegationLeaderRouteHandler> route;
  std::unique_ptr<Controller::TaskDelegation> tasks;
  std::atomic<int> executed{0};
  std::atomic<bool> block{false};
  bool has_executor = false;

  void Init(const naim::GossipView& seed, const Send& send) {
    db = PrepareDb(name);
    store = std::make_unique<naim::ControllerStore>(db.string());
    store->Initialize();
    gossip = std::make_unique<Controller::GossipService>(
        name, url,
        [](const std::string&, const Json&) { return Json::object(); },
        []() { return naim::NodeState{}; }, 1000, 1, seed);
    source = std::make_unique<Controller::GossipNetworkSnapshotSource>(
        *store, name, *gossip);
    leader = std::make_unique<Controller::NetworkLeaderState>(name);
    leader->Reconcile(*store, MakeSnapshot());
    const auto exchange = [&send](const std::string& endpoint,
                                  const Json& message) {
      return send(endpoint, "/api/v1/delegation/exchange", message);
    };
    tasks = std::make_unique<Controller::TaskDelegation>(
        ":memory:", Adapter(), exchange,
        Controller::TaskDelegation::Clock{}, nullptr);
    route = std::make_unique<Controller::DelegationLeaderRouteHandler>(
        leader.get(), gossip.get(), source.get(), url, send,
        [this]() { return tasks->Identity(); },
        [this](const Json& approval) { tasks->Approve(approval); });
    route->SetClock([]() { return kNow; });
  }
  ~NodeProcess() {
    std::error_code ignored;
    std::filesystem::remove(db, ignored);
  }

  // Local executor: present only on controllers that can run work.
  Controller::TaskDelegation::Adapter Adapter() {
    return {[this](const std::string& requested) {
              Json result = Json::array();
              if (!has_executor)
                return result;
              if (requested.empty() || requested == "llm.generate")
                result.push_back({{"operation", "llm.generate"},
                                  {"runtime", "cuda-runtime"},
                                  {"backend", "cuda"},
                                  {"available_memory_bytes", 8192},
                                  {"available_slots", 2},
                                  {"ready", true},
                                  {"prepare_allowed", true}});
              return result;
            },
            [this](const Json&, const Json&,
                   const Controller::TaskDelegation::Cancelled&) {},
            [this](const Json&, const Json&,
                   const Controller::TaskDelegation::Emit&,
                   const Controller::TaskDelegation::Cancelled& cancelled) {
              // Block keeps a delegated task running so the lifecycle test
              // can observe it and cancel it over the fresh pair.
              while (block.load() && !cancelled())
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
              if (cancelled())
                return Json::object();
              ++executed;
              return Json::object();
            },
            nullptr};
  }

  Json Task(const std::string& id) {
    return {{"id", id},
            {"operation", "llm.generate"},
            {"requirements", {{"backend", "cuda"}}},
            {"input", {{"prompt", "x"}}},
            {"deadline_ms", NowMs() + 60000}};
  }
};

// The in-process dispatcher: routes url+path to the node's route handler or
// its task exchange, exactly like the controller HTTP server does.
Send MakeDispatcher(std::map<std::string, NodeProcess*>& nodes) {
  return [&nodes](const std::string& url, const std::string& path,
                  const Json& body) {
    const auto found = nodes.find(url);
    if (found == nodes.end())
      throw std::runtime_error("no controller at " + url);
    auto& node = *found->second;
    if (path == "/api/v1/delegation/exchange")
      return node.tasks->Receive(body);
    HttpRequest request;
    request.method = "POST";
    request.path = path;
    request.body = body.dump();
    request.headers["content-type"] = "application/json";
    const auto response = node.route->TryHandle(node.db.string(), "", RoutedRequest(request));
    if (!response.has_value())
      throw std::runtime_error("no route for " + path);
    return Json::parse(response->body);
  };
}

}  // namespace

namespace {

NodeProcess* Find(std::map<std::string, NodeProcess*>& nodes,
                  const std::string& name) {
  for (auto& [url, node] : nodes)
    if (node->name == name)
      return node;
  throw std::runtime_error("no node " + name);
}

bool PeerHas(Controller::TaskDelegation& tasks,
             const std::string& fingerprint) {
  for (const auto& peer : tasks.Peers())
    if (peer.at("approval").at("identity").at("fingerprint") == fingerprint &&
        peer.at("active").get<bool>())
      return true;
  return false;
}

// Builds the three-controller network keyed by URL; the dispatcher is created
// first so every node's exchange/route callbacks can reach the whole network.
void BuildNetwork(std::map<std::string, NodeProcess*>& nodes,
                  std::vector<std::unique_ptr<NodeProcess>>& owned,
                  Send& send) {
  send = MakeDispatcher(nodes);
  const auto make = [&](const std::string& name, const std::string& url,
                        bool executor) {
    auto node = std::make_unique<NodeProcess>();
    node->name = name;
    node->url = url;
    node->has_executor = executor;
    nodes[url] = node.get();
    owned.push_back(std::move(node));
  };
  make("leader", "http://leader", false);
  make("follower", "http://follower", false);
  make("target", "http://target", true);
  for (auto& node : owned)
    node->Init(MakeSeed(), send);
}

Json Requester(Controller::TaskDelegation& requester,
               const std::string& endpoint) {
  return {{"identity", requester.Identity()}, {"endpoint", endpoint}};
}

// Wires the follower's real LeaderPairing client into its delegation as the
// leader-pairing resolver (the production wiring shape).
void WireFollowerPairing(std::map<std::string, NodeProcess*>& nodes,
                         const Send& send, NodeProcess* follower) {
  auto* target = Find(nodes, "target");
  follower->tasks->Approve({{"identity", target->tasks->Identity()}, {"endpoint", target->url},
      {"policy", {{"send_operations", Json::array({"llm.generate"})},
                  {"receive_operations", Json::array()}, {"max_concurrent", 2},
                  {"max_duration_ms", 3600000}}}});
  auto pairing = std::make_shared<Controller::LeaderPairing>(
      send, [follower]() { return follower->tasks->Identity(); },
      follower->url);
  pairing->leader_endpoint = [follower]() -> std::optional<std::string> {
    const auto name = follower->leader->CurrentLeader();
    if (!name)
      return std::nullopt;
    const auto view = follower->gossip->View();
    const auto found = view.find(*name);
    if (found == view.end() || found->second.controller_url.empty())
      return std::nullopt;
    return found->second.controller_url;
  };
  follower->tasks->SetLeaderPairingResolver(
      [pairing](const Json& task) { return pairing->PairForTask(task); });
}

// Verify approval, origin, freshness and replay checks on the production channel.
void TestPlanningChannel() {
  std::map<std::string, NodeProcess*> nodes;
  std::vector<std::unique_ptr<NodeProcess>> owned;
  Send send;
  BuildNetwork(nodes, owned, send);
  auto* a = Find(nodes, "follower");
  auto* b = Find(nodes, "target");
  const auto approve = [](NodeProcess* local, NodeProcess* peer) {
    local->tasks->Approve({{"identity", peer->tasks->Identity()}, {"endpoint", peer->url},
        {"policy", {{"send_operations", Json::array({"llm.generate"})},
                    {"receive_operations", Json::array({"llm.generate"})},
                    {"max_concurrent", 2}, {"max_duration_ms", 60000}}}});
  };
  approve(a, b);
  approve(b, a);
  const auto peer = b->tasks->Identity().at("fingerprint").get<std::string>();
  Controller::PlanningChannel channel(*b->tasks, MakeSeed(), b->name);
  const std::string path = "/api/v1/leader/pair";
  const Json body{{"requester", Requester(*a->tasks, a->url)}, {"operation", "llm.generate"}};
  const auto request = [&] {
    return a->tasks->Seal(peer, {{"planning_route", path}, {"body", body}});
  };
  const auto message = request();
  Expect(channel.OpenRequest(message, path) == body, "a signed planning request must open");
  const auto denied = [&](const Json& envelope, const std::string& route) {
    try {
      (void)channel.OpenRequest(envelope, route);
      return false;
    } catch (const std::exception&) {
      return true;
    }
  };
  Expect(denied(message, path), "a planning nonce can be used only once");
  Expect(denied(request(), "/api/v1/leader/target"), "a planning request is route specific");
  const std::string gossip = "/api/v1/gossip/exchange";
  auto state = MakeSeed().at(a->name);
  const auto report = [&] {
    return a->tasks->Seal(peer, {{"planning_route", gossip},
        {"body", naim::SerializeGossipView({{a->name, state}})}});
  };
  state.load.observed_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  Expect(!denied(report(), gossip), "allow the approved peer's own fresh report");
  state.version = 9223372036854775807ULL;
  Expect(denied(report(), gossip), "reject an excessive version");
  state.version = 2;
  state.load.observed_at_ms += 600000;
  Expect(denied(report(), gossip), "reject reports from the future");
  b->tasks->Revoke(a->tasks->Identity().at("fingerprint"));
  Expect(denied(request(), path), "revoked controllers must not exchange planning messages");
  Expect(Controller::PlanningChannel::ValidEndpoint("http://node-a:8080") &&
         !Controller::PlanningChannel::ValidEndpoint("http://node-a:70000") &&
         !Controller::PlanningChannel::ValidEndpoint("http://node-a/path"),
         "planning accepts bounded HTTP origins only");
}

void TestFullDelegationChain() {
  std::map<std::string, NodeProcess*> nodes;
  std::vector<std::unique_ptr<NodeProcess>> owned;
  Send send;
  BuildNetwork(nodes, owned, send);
  auto* follower = Find(nodes, "follower");
  auto* target = Find(nodes, "target");
  const auto target_fp = target->tasks->Identity().at("fingerprint")
                             .get<std::string>();

  // The pure selection API: a cuda task skips the CPU-only follower.
  naim::DelegationRequirements requirements;
  requirements.operation = "llm.generate";
  requirements.backend = "cuda";
  const auto selection = naim::SelectDelegationTarget(
      {MakeNode("leader", 0.2, 0, 2), MakeNode("follower", 0.9, 0, 1),
       MakeNode("target", 0.3, 2, 1)},
      "leader", requirements);
  Expect(selection.controller.has_value() && *selection.controller == "target",
         "the pure selection picks the freest GPU controller");

  // Only the leader answers the target query.
  HttpRequest probe;
  probe.method = "POST";
  probe.path = "/api/v1/leader/target";
  probe.body = Json{{"operation", "llm.generate"}}.dump();
  const auto probe_response =
      follower->route->TryHandle(follower->db.string(), "", RoutedRequest(probe));
  Expect(probe_response.has_value() && probe_response->status_code == 409,
         "a non-leader refuses the target query");

  // The follower wires the real LeaderPairing client into its delegation.
  WireFollowerPairing(nodes, send, follower);

  follower->tasks->Submit("owner-1", 1, follower->Task("t-1"));
  for (int i = 0; i < 300 && target->executed.load() == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  Expect(target->executed.load() == 1,
         "the leader-proposed target executed the delegated task");
  const auto journal = follower->tasks->List("owner-1");
  Expect(journal.size() == 1, "the task is journaled on the follower");
  Expect(journal[0].at("peer") == target_fp,
         "the follower journal names the leader-proposed peer");
  Expect(PeerHas(*follower->tasks, target_fp),
         "the follower marked the proposed endpoint as its pair");
  Expect(PeerHas(*target->tasks,
                 follower->tasks->Identity().at("fingerprint")
                     .get<std::string>()),
         "the target approved the leader-named requester");
  std::cout << "ok: leader-api-full-delegation-chain\n";
}

// The ready-made mechanism's lifecycle OVER the leader-proposed pair: Read
// polls the paired peer for live state/events and refreshes the journal, and
// Cancel reaches the peer so a running delegated task stops. This is the part
// that must keep working once the overloaded controller holds its pair.
void TestDelegatedLifecycleOverPair() {
  std::map<std::string, NodeProcess*> nodes;
  std::vector<std::unique_ptr<NodeProcess>> owned;
  Send send;
  BuildNetwork(nodes, owned, send);
  auto* follower = Find(nodes, "follower");
  auto* target = Find(nodes, "target");
  WireFollowerPairing(nodes, send, follower);

  // A completed delegated task: Read polls the peer and the journal refreshes.
  follower->tasks->Submit("owner-l", 1, follower->Task("t-1"));
  Json read;
  for (int i = 0; i < 300; ++i) {
    read = follower->tasks->Read("owner-l", "t-1");
    if (read.value("phase", std::string{}) == "completed")
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  Expect(read.value("phase", std::string{}) == "completed",
         "Read over the pair reports the delegated task completed");
  Expect(read.contains("events"), "the peer read carries the event stream");
  const auto refreshed = follower->tasks->List("owner-l");
  Expect(refreshed.size() == 1 &&
             refreshed[0].at("phase") == "completed",
         "Read refreshed the delegating journal from the peer");
  Expect(target->executed.load() == 1, "the target executed the task once");

  // A running delegated task: Cancel reaches the peer and stops it.
  target->block.store(true);
  follower->tasks->Submit("owner-l", 1, follower->Task("t-2"));
  Json running;
  for (int i = 0; i < 300; ++i) {
    running = follower->tasks->Read("owner-l", "t-2");
    if (running.value("phase", std::string{}) == "running")
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  Expect(running.value("phase", std::string{}) == "running",
         "the blocked delegated task is observed running over the pair");
  const auto cancelled = follower->tasks->Cancel("owner-l", "t-2");
  Expect(cancelled.contains("phase"), "cancel returns the peer's receipt");
  Json stopped;
  for (int i = 0; i < 300; ++i) {
    stopped = follower->tasks->Read("owner-l", "t-2");
    if (stopped.value("phase", std::string{}) == "cancelled")
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  Expect(stopped.value("phase", std::string{}) == "cancelled",
         "the delegated task is cancelled over the pair");
  Expect(target->executed.load() == 1,
         "the cancelled delegated task never executed");
  target->block.store(false);
  std::cout << "ok: leader-api-delegated-lifecycle\n";
}

}  // namespace

namespace {

// The route payloads themselves: leader-target, leader-confirm and
// network-pair answer exactly what the follower-side client expects.
void TestRoutePayloads() {
  std::map<std::string, NodeProcess*> nodes;
  std::vector<std::unique_ptr<NodeProcess>> owned;
  Send send;
  BuildNetwork(nodes, owned, send);
  auto* follower = Find(nodes, "follower");
  auto* target = Find(nodes, "target");
  const auto requester = Requester(*follower->tasks, "http://follower");
  const auto requester_fp =
      requester.at("identity").at("fingerprint").get<std::string>();

  const auto proposal = send(
      "http://leader", "/api/v1/leader/target",
      {{"operation", "llm.generate"},
       {"requirements", {{"backend", "cuda"}}},
       {"requester", requester}});
  Expect(proposal.value("controller_name", std::string{}) == "target",
         "the leader names the GPU controller");
  Expect(proposal.value("endpoint", std::string{}) == "http://target",
         "the leader returns the target endpoint");

  const auto confirmed = send(
      "http://leader", "/api/v1/leader/confirm",
      {{"requester_fingerprint", requester_fp},
       {"controller_name", "target"},
       {"operation", "llm.generate"}});
  Expect(confirmed.value("approved", false),
         "the leader confirms its own proposal");
  const auto unproposed = send(
      "http://leader", "/api/v1/leader/confirm",
      {{"requester_fingerprint", requester_fp},
       {"controller_name", "target"},
       {"operation", "worker.run"}});
  Expect(!unproposed.value("approved", true),
         "an unproposed operation is not confirmed");

  const auto paired = send(
      "http://target", "/api/v1/leader/pair",
      {{"requester", requester}, {"operation", "llm.generate"}});
  Expect(paired.value("endpoint", std::string{}) == "http://target",
         "the target returns its own endpoint");
  Expect(paired.at("identity").at("fingerprint") ==
             target->tasks->Identity().at("fingerprint"),
         "the target returns its own identity");
  Expect(paired.at("policy").at("send_operations").size() == 1 &&
             paired.at("policy").at("send_operations")[0] == "llm.generate",
         "the pair policy carries the operation");
  Expect(PeerHas(*target->tasks, requester_fp),
         "the leader-confirmed target approved the requester");
  std::cout << "ok: leader-api-route-payloads\n";
}

// The connector service exposes the delegation service (identity, approvals,
// the resolver hook) and the hook degrades to the legacy no_capacity path.
void TestConnectorServiceApi() {
  auto db = PrepareDb("connector-api");
  // The delegation HTTP layer reads executor profiles from the main controller
  // store, so the store schema must exist before the service is built.
  {
    naim::ControllerStore schema(db.string());
    schema.Initialize();
  }
  // Named locals: the service chain holds references to the sign-in settings
  // and the telemetry store, so they must outlive the service.
  const Controller::SignInSettings sign_in;
  const Controller::TelemetryLiveStore telemetry;
  Controller::ControllerConnectorService service(db.string(), sign_in,
                                                 telemetry);
  auto& delegation = service.delegation();
  const auto identity = delegation.tasks().Identity();
  Expect(identity.contains("fingerprint") &&
             !identity.at("fingerprint").get<std::string>().empty(),
         "the connector service exposes the delegation identity");
  delegation.tasks().SetLeaderPairingResolver(
      [](const Json&) { return Json::object(); });
  bool refused = false;
  try {
    delegation.tasks().Submit(
        "owner-x", 1,
        {{"id", "t-x"},
         {"operation", "llm.generate"},
         {"requirements", Json::object()},
         {"input", Json::object()},
         {"deadline_ms", NowMs() + 60000}});
  } catch (const Controller::TaskDelegationError& error) {
    refused = error.code() == "no_capacity";
  }
  Expect(refused, "an empty proposal degrades to no_capacity");
  delegation.tasks().SetLeaderPairingResolver(nullptr);
  service.Shutdown();
  std::error_code ignored;
  std::filesystem::remove(db, ignored);
  std::filesystem::remove(db.string() + ".delegation", ignored);
  std::cout << "ok: leader-api-connector-service\n";
}

}  // namespace

int leader_api_tests() {
  TestPlanningChannel();
  TestFullDelegationChain();
  TestDelegatedLifecycleOverPair();
  TestRoutePayloads();
  TestConnectorServiceApi();
  return 0;
}