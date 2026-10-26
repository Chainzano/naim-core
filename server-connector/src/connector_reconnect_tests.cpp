// Regression tests for the proxy reconnection feature (unit + in-process
// integration, mirroring tests/delegation_reconnect_test.sh):
//
//  1. connector_pairing_state_tests — the Connector pairing state machine:
//     pair formation, bidirectional pair lookup, and RemoveNode semantics
//     (the surviving partner must return to the availability lists so the
//     pair can be re-established while the proxy is alive).
//  2. connector_proxy_reconnect_tests — the full scenario over the real
//     websocket transport:
//       * the pair is established and BOTH nodes are told about it (the free
//         node must reach Ready too, not only the overloaded one);
//       * when one node hard-dies, its partner is notified the pair is gone;
//       * when the proxy is killed and restarted on the same port, the
//         surviving node re-establishes the WS session (error path + the
//         status-loop fallback, surviving the rate-limited immediate retry)
//         and the pair re-forms — this is the stall regression: without the
//         fallback the node would give up after the first refused connect.
#include <app/controller_connector_service.h>

#include <connector_proxy_server.h>
#include <connector_store.h>
#include <connector.h>
#include <telemetry/telemetry_live_store.h>

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

namespace asio = boost::asio;
namespace fs = std::filesystem;
using naim::connector_server::Connector;
using naim::connector_server::ConnectorProxyServer;
using naim::connector_server::ConnectorRuntimeConfig;
using naim::connector_server::NodeLocation;
using naim::controller::ControllerConnectorService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

int FindFreePort() {
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(
      io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  return static_cast<int>(acceptor.local_endpoint().port());
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, std::chrono::seconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return predicate();
}

struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() /
           ("rcr_" + std::to_string(::getpid()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch()
                               .count()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// ControllerConnectorService over the real proxy transport; only the existing
// virtual seams are overridden (no HTTP ping, per-node forced load).
class ReconnectNode final : public ControllerConnectorService {
 public:
  ReconnectNode(const std::string& db_path, const std::string& node_name,
                int proxy_port)
      : ControllerConnectorService(db_path, "127.0.0.1", node_name, 0,
                                   proxy_port),
        overloaded_(false) {
    setStatus(Available);  // start Available so the status loop fires at once
  }
  void set_overloaded(bool value) { overloaded_ = value; }
  bool isOverload() const override { return overloaded_; }
  void resolvePing() override {}

 private:
  bool overloaded_;
};

// Drives the proxy io_context + the nodes' io_contexts on one thread. Unlike
// the delegation test's ProxyPump this one never calls proxy->RequestStop():
// the reconnect test destroys the proxies explicitly (hard-stop semantics,
// equivalent to the script's kill). Contexts are held as shared_ptr copies so
// the pump never polls a destroyed node io_context.
struct Pump {
  std::mutex mutex_;
  std::vector<std::shared_ptr<asio::io_context>> contexts_;
  std::atomic<ConnectorProxyServer*> proxy_{nullptr};
  std::atomic<bool> running_{true};
  std::thread thread_;

  Pump() {
    thread_ = std::thread([this] {
      while (running_.load(std::memory_order_acquire)) {
        std::vector<std::shared_ptr<asio::io_context>> snapshot;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          snapshot = contexts_;
        }
        if (auto* proxy = proxy_.load(std::memory_order_acquire)) {
          proxy->Pull();
        }
        for (auto& context : snapshot) {
          context->poll();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }
  ~Pump() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  void set_proxy(ConnectorProxyServer* proxy) {
    proxy_.store(proxy, std::memory_order_release);
  }
  void add_context(const std::shared_ptr<asio::io_context>& context) {
    std::lock_guard<std::mutex> lock(mutex_);
    contexts_.push_back(context);
  }
  // Drop the pump's reference to a node context. Combined with the node's own
  // destruction this lets the context be destroyed, which abandons the
  // session's pending read op and closes the socket — the in-process
  // equivalent of the node process exiting (kill -9).
  void drop_context(const asio::io_context* context) {
    std::lock_guard<std::mutex> lock(mutex_);
    contexts_.erase(
        std::remove_if(contexts_.begin(), contexts_.end(),
                       [context](const auto& ctx) { return ctx.get() == context; }),
        contexts_.end());
  }
};

}  // namespace

// Unit test for the Connector pairing state machine (the proxy's pairing
// brain). Focus: pair formation/lookup and RemoveNode semantics — when one
// side of a pair leaves, the surviving partner must return to the
// availability lists so a replacement node can be paired while the proxy is
// alive (no proxy restart required).
int connector_pairing_state_tests() {
  // A null server means RecalculatePairs forms pairs without pushing
  // notifications — exactly what a state-machine unit test wants.
  Connector connector(nullptr);

  // 1. An overloaded node and a free node form a pair, visible from BOTH
  //    sides (GetPair is bidirectional).
  connector.UpdateNode(NodeLocation{"node-over", "", 1, 0.9f});
  connector.UpdateNode(NodeLocation{"node-free", "", 1, 0.1f});
  connector.RecalculatePairs();
  Expect(connector.GetPair("node-over") == "node-free",
         "overloaded node is paired with the free node");
  Expect(connector.GetPair("node-free") == "node-over",
         "free node resolves the pair back (bidirectional lookup)");
  Expect(connector.HasPair("node-over") && connector.HasPair("node-free"),
         "HasPair is true on both sides of the pair");

  // 2. The free node is consumed: a second overloaded node gets no pair.
  connector.UpdateNode(NodeLocation{"node-over2", "", 1, 0.9f});
  connector.RecalculatePairs();
  Expect(connector.GetPair("node-over2").empty(),
         "no second pair while the only free node is already used");

  // 3. The OVERLOADED side leaves: the free partner must be released back to
  //    the availability list and can be re-paired with a waiting node.
  Expect(connector.RemoveNode(NodeLocation{"node-over", "", 0, 0.0f}),
         "RemoveNode of the paired overloaded node");
  Expect(connector.HasPair("node-free") == false,
         "free node is unpaired immediately after its partner left");
  Expect(connector.GetPair("node-over2").empty(),
         "waiting node is still unpaired before the recompute");
  connector.RecalculatePairs();
  Expect(connector.GetPair("node-over2") == "node-free",
         "waiting overloaded node is re-paired with the released free node "
         "(no proxy restart needed)");
  Expect(connector.GetPair("node-free") == "node-over2",
         "released free node resolves the new pair back");

  // 4. The FREE side leaves: the overloaded partner loses the pair (no ghost
  //    pairing) and is released back to the overload list.
  Expect(connector.RemoveNode(NodeLocation{"node-free", "", 0, 0.0f}),
         "RemoveNode of the free node");
  connector.RecalculatePairs();
  Expect(connector.GetPair("node-over2").empty(),
         "overloaded node is unpaired after the free node left");
  Expect(connector.HasPair("node-over2") == false,
         "no ghost pair remains for the surviving overloaded node");
  connector.UpdateNode(NodeLocation{"node-free3", "", 1, 0.1f});
  connector.RecalculatePairs();
  Expect(connector.GetPair("node-over2") == "node-free3",
         "released overloaded node pairs with the newly arrived free node");

  // 5. RecalculatePairs with nothing to pair must be a no-op, not a crash.
  Expect(connector.RemoveNode(NodeLocation{"node-over2", "", 0, 0.0f}),
         "RemoveNode of the remaining paired node");
  Expect(connector.RemoveNode(NodeLocation{"node-free3", "", 0, 0.0f}),
         "RemoveNode of the last node");
  connector.RecalculatePairs();

  std::printf("connector pairing state (pair formation + RemoveNode): OK\n");
  return 0;
}


// Full in-process integration: proxy kill + restart over the real websocket
// transport (the unit-level equivalent of tests/delegation_reconnect_test.sh).
int connector_proxy_reconnect_tests() {
  TempDir temp;
  unsetenv("NAIM_HOSTD_NODE_NAME");  // nodes must keep their exact test names
  // The "free" node reports its load from the live telemetry store; reset it
  // so the machine's real load cannot tip the free node over the 0.5 threshold
  // and break the pairing deterministically.
  naim::controller::TelemetryLiveStore::Instance().ResetForTests();

  const std::string db_a = (temp.path / "rc-a.sqlite").string();
  const std::string db_b = (temp.path / "rc-b.sqlite").string();
  const std::string db_a2 = (temp.path / "rc-a2.sqlite").string();

  const int proxy_port = FindFreePort();
  const ConnectorRuntimeConfig config{
      "connector_reconnect_test", "127.0.0.1", FindFreePort(), proxy_port};

  auto pump = std::make_unique<Pump>();

  // ---- Phase 1: the pair forms and BOTH sides are told about it ----
  auto proxy1 = std::make_unique<ConnectorProxyServer>(config);
  Expect(proxy1->Run() == 0, "phase1: connector proxy started");

  auto node_a = std::make_unique<ReconnectNode>(db_a, "rc-node-a", proxy_port);
  auto node_b = std::make_unique<ReconnectNode>(db_b, "rc-node-b", proxy_port);
  node_a->set_overloaded(true);   // A is the overloaded node that delegates
  node_b->set_overloaded(false);  // B is the free neighbour that receives
  node_a->run();
  node_b->run();
  // Raw pointers only: the pump is the extra owner of the contexts besides
  // the nodes themselves. The test must NOT hold shared_ptr copies — then
  // the contexts (and with them the pending session ops and the sockets)
  // would outlive the nodes and the proxy would never see a disconnect.
  const asio::io_context* ctx_a = node_a->ioContext().get();
  pump->add_context(node_a->ioContext());
  pump->add_context(node_b->ioContext());
  pump->set_proxy(proxy1.get());

  Expect(WaitUntil([&] {
             return node_a->status() == ControllerConnectorService::Ready &&
                    node_b->status() == ControllerConnectorService::Ready;
         }, std::chrono::seconds(15)),
         "phase1: BOTH nodes reached Ready (the free node is notified about "
         "the pair too, not only the overloaded one)");

  // ---- Phase 2: node A hard-dies; the partner B is told the pair is gone ----
  // Destroying the node keeps its client session alive (the pending read op
  // self-captures the session), so also drop the pump's reference to A's
  // io_context: the context destruction abandons the op, closes the socket,
  // and the proxy sees the disconnect exactly like a killed process.
  node_a.reset();
  pump->drop_context(ctx_a);
  Expect(WaitUntil(
             [&] { return node_b->status() == ControllerConnectorService::Available; },
             std::chrono::seconds(10)),
         "phase2: surviving partner B was told the pair is gone "
         "(proxystatus has_pair=false); without the notification B would "
         "linger in Ready indefinitely");


  // ---- Phase 3: the proxy is killed and restarted on the same port ----
  // proxy1's destruction closes every WS session (kill -9 equivalent). Node B
  // must survive this: its error path triggers a reconnect whose async_connect
  // is likely refused (proxy2 is not up yet), the retry is rate-limited, and
  // the status-loop fallback keeps re-arming the attempt until proxy2 accepts.
  // Without that fallback the node stalls after the first refused connect —
  // the exact regression the 1s rate limiter introduced.
  pump->set_proxy(nullptr);
  proxy1.reset();

  auto proxy2 = std::make_unique<ConnectorProxyServer>(config);
  Expect(proxy2->Run() == 0, "phase3: proxy restarted on the same port");

  auto node_a2 = std::make_unique<ReconnectNode>(db_a2, "rc-node-a2", proxy_port);
  node_a2->set_overloaded(true);
  node_a2->run();
  const asio::io_context* ctx_a2 = node_a2->ioContext().get();
  const asio::io_context* ctx_b = node_b->ioContext().get();
  pump->add_context(node_a2->ioContext());
  pump->set_proxy(proxy2.get());

  Expect(WaitUntil([&] {
             return node_a2->status() == ControllerConnectorService::Ready &&
                    node_b->status() == ControllerConnectorService::Ready;
         }, std::chrono::seconds(30)),
         "phase3: after the proxy restart the pair re-formed — new overloaded "
         "node A2 and the surviving node B are both Ready (B reconnected via "
         "the error path + status-loop fallback and re-paired)");
  Expect(node_a2->status() == ControllerConnectorService::Ready,
         "phase3: new overloaded node A2 is Ready");
  Expect(node_b->status() == ControllerConnectorService::Ready,
         "phase3: surviving node B reconnected and re-paired (no stall)");

  // Teardown: drop the proxy from the pump, destroy the nodes and their
  // contexts (the client sessions die with the contexts and close the sockets
  // while the proxy is still alive to see the disconnects), then the proxy,
  // then the pump. Reversing the node/proxy order would complete a node's
  // pending read after the node is destroyed (use-after-free).
  pump->set_proxy(nullptr);
  node_a2.reset();
  pump->drop_context(ctx_a2);
  node_b.reset();
  pump->drop_context(ctx_b);
  proxy2.reset();
  pump.reset();

  std::printf("connector proxy reconnect (kill + restart, both sides re-paired): OK\n");
  return 0;
}

// In-process integration test for the connector's SQLite persistence, driven
// over the real websocket transport: the proxy is configured with a db path,
// two nodes (one overloaded, one free) connect and form a pair, and we verify
// the nodes, the pair, and the status history all land in the database. We then
// hard-kill the overloaded node and verify the pair is marked broken and the
// node is recorded offline.
int connector_store_integration_tests() {
  TempDir temp;
  const std::string connector_db = (temp.path / "connector.sqlite").string();
  const std::string node_a_db = (temp.path / "node-a.sqlite").string();
  const std::string node_b_db = (temp.path / "node-b.sqlite").string();

  const int proxy_port = FindFreePort();
  ConnectorRuntimeConfig config;
  config.service_id = "connector_store_integration";
  config.listen_host = "127.0.0.1";
  config.listen_port = FindFreePort();
  config.listen_proxy_port = proxy_port;
  config.db_path = connector_db;  // enable SQLite persistence
  config.status_history_limit = 50;

  auto pump = std::make_unique<Pump>();
  auto proxy = std::make_unique<ConnectorProxyServer>(config);
  Expect(proxy->Run() == 0, "proxy started with a db path");

  auto node_a = std::make_unique<ReconnectNode>(node_a_db, "int-node-a", proxy_port);
  auto node_b = std::make_unique<ReconnectNode>(node_b_db, "int-node-b", proxy_port);
  node_a->set_overloaded(true);   // A delegates (the overloaded node)
  node_b->set_overloaded(false);  // B receives (the free neighbour)
  node_a->run();
  node_b->run();
  const asio::io_context* ctx_a = node_a->ioContext().get();
  pump->add_context(node_a->ioContext());
  pump->add_context(node_b->ioContext());
  pump->set_proxy(proxy.get());

  Expect(WaitUntil([&] {
             return node_a->status() == ControllerConnectorService::Ready &&
                    node_b->status() == ControllerConnectorService::Ready;
           }, std::chrono::seconds(15)),
         "both nodes reached Ready (a pair formed)");

  // The proxy persists synchronously on its io thread; poll the DB until both
  // nodes are recorded as "paired" (a couple of heartbeats after the pair forms).
  Expect(WaitUntil([&] {
           naim::connector_server::ConnectorStore s(connector_db);
           s.Initialize();
           bool a_paired = false;
           bool b_paired = false;
           for (const auto& n : s.LoadNodes()) {
             if (n.node_name == "int-node-a") a_paired = (n.state == "paired");
             if (n.node_name == "int-node-b") b_paired = (n.state == "paired");
           }
           return a_paired && b_paired;
         }, std::chrono::seconds(15)),
         "both nodes recorded as 'paired' in sqlite");

  {
    naim::connector_server::ConnectorStore store(connector_db);
    store.Initialize();
    Expect(store.LoadNodes().size() == 2, "both nodes persisted");

    auto active = store.LoadPairs(std::string("active"));
    Expect(active.size() == 1, "exactly one active pair persisted");
    Expect(!active.empty() && active.front().overload_node == "int-node-a" &&
               active.front().free_node == "int-node-b",
           "pair stored as (overload=int-node-a, free=int-node-b)");

    Expect(!store.LoadNodeStatus("int-node-a").empty(), "node-a has status history");
    Expect(!store.LoadNodeStatus("int-node-b").empty(), "node-b has status history");
  }

  // Hard-kill node A: its socket closes, the proxy marks the pair broken and
  // records A as offline, and tells B the pair is gone.
  node_a.reset();
  pump->drop_context(ctx_a);
  Expect(WaitUntil(
             [&] { return node_b->status() == ControllerConnectorService::Available; },
             std::chrono::seconds(10)),
         "surviving partner B was told the pair is gone");

  {
    naim::connector_server::ConnectorStore store(connector_db);
    store.Initialize();
    Expect(store.LoadPairs(std::string("active")).empty(),
           "no active pairs after node A left");
    Expect(store.LoadPairs(std::string("broken")).size() == 1,
           "pair marked broken after node A left");
    auto node_a_rec = store.LoadNode("int-node-a");
    Expect(node_a_rec.has_value() && node_a_rec->state == "offline",
           "node A recorded offline after disconnect");
    auto node_b_rec = store.LoadNode("int-node-b");
    Expect(node_b_rec.has_value() && node_b_rec->state == "free",
           "surviving node B back to 'free' after its pair broke");
  }

  // Teardown: freeze the proxy and stop the pump FIRST (this joins its thread,
  // so no io_context is polled while we destroy the node). If the node's
  // context were still being polled while the node object is gone, the proxy
  // closing the socket would run the session error handler on freed memory.
  // With the pump stopped the node's context is abandoned cleanly, then the
  // proxy is destroyed.
  pump->set_proxy(nullptr);
  pump.reset();
  node_b.reset();
  proxy.reset();

  std::printf("connector store integration (proxy -> sqlite): OK\n");
  return 0;
}
