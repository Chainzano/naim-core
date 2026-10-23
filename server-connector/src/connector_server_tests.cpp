#include "connector_server_tests.h"
#include <connector_server.h>
#include <app/controller_connector_service.h>
#include <communication/communication_http_service.h>
#include <http/controller_http_route_handlers.h>
#include <naim/state/demo_state.h>
#include <naim/state/sqlite_store.h>
#include <nlohmann/json.hpp>
#include <cstdio>
#include <iostream>
#include <filesystem>
#include <stdexcept>
#include <unistd.h>
#include <boost/asio.hpp>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdlib>



namespace {
namespace fs = std::filesystem;
using naim::ControllerStore;


using naim::controller::CommunicationHttpService;

using naim::controller::ControllerConnectorService;
using naim::controller::CommunicationServiceHandler;
using naim::connector_server::ConnectorProxyServer;
using naim::connector_server::ConnectorRuntimeConfig;
void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}
struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() / ("cdt_" + std::to_string(::getpid()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};
void RenameDemoPlaneForTest(naim::DesiredState& state, const std::string& plane_name) {
  const std::string shared_disk = "plane-" + plane_name + "-shared";
  state.plane_name = plane_name;
  state.plane_shared_disk_name = shared_disk;
  state.control_root = "/naim/shared/control/" + plane_name;
  for (auto& disk : state.disks) {
    disk.plane_name = plane_name;
    if (disk.kind == naim::DiskKind::PlaneShared) {
      disk.name = shared_disk;
      if (disk.owner_name == "alpha") {
        disk.owner_name = plane_name;
      }
    }
  }
  for (auto& instance : state.instances) {
    instance.plane_name = plane_name;
    if (instance.shared_disk_name == "plane-alpha-shared") {
      instance.shared_disk_name = shared_disk;
    }
    if (auto it = instance.environment.find("NAIM_PLANE_NAME");
        it != instance.environment.end()) {
      it->second = plane_name;
    }
    if (auto it = instance.environment.find("NAIM_CONTROL_ROOT");
        it != instance.environment.end()) {
      it->second = state.control_root;
    }
    if (auto it = instance.labels.find("naim.plane"); it != instance.labels.end()) {
      it->second = plane_name;
    }
  }
}

class TestNodeConnectorService final : public ControllerConnectorService {
 public:
  TestNodeConnectorService(const std::string& db_path, const std::string& node_name)
      : ControllerConnectorService(db_path, "127.0.0.1", node_name, 1, 1) {
    setStatus(Ready);
  }
  bool force_delegate_all = false;
  TestNodeConnectorService* pair = nullptr;
  bool isOverload() const override {
    if (force_delegate_all) {
      return true;
    }
    return ControllerConnectorService::isOverload();
  }
  void resolvePing() override {}
  HttpResponse ExecuteLocalPlaneCreate(const std::string& db_path,
                                       const std::string&,
                                       const HttpRequest& request) override;
 protected:
  void CreatePlanImpl(const std::string& plane_name) override;
};

HttpResponse TestNodeConnectorService::ExecuteLocalPlaneCreate(
    const std::string& db_path, const std::string&,
    const HttpRequest& request) {
  std::string requested = "local-create-stub";
  try {
    const auto payload = nlohmann::json::parse(request.body, nullptr, false);
    if (payload.is_object()) {
      const auto direct = payload.value("plane_name", "");
      if (!direct.empty()) {
        requested = direct;
      }
    }
  } catch (...) {
  }
  // Reuse the demo topology so the delegated bundle already carries a valid
  // desired-state v2 payload (non-empty topology.nodes) for the pair node.
  naim::DesiredState state = naim::BuildDemoState();
  RenameDemoPlaneForTest(state, requested);
  state.plane_mode = naim::PlaneMode::Compute;
  ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(state, 1);
  HttpResponse response;
  response.status_code = 200;
  response.content_type = "application/json";
  response.body = nlohmann::json{{"status", "ok"},
                                 {"action", "create-plane"},
                                 {"plane_name", state.plane_name}}
                      .dump();
  response.headers["Content-Type"] = response.content_type;
  return response;
}
void TestNodeConnectorService::CreatePlanImpl(const std::string& plane_name) {
  if (status() != Ready) {
    throw std::runtime_error("CreatePlan: pair not ready");
  }
  if (pair == nullptr) {
    throw std::runtime_error("CreatePlan: pair not linked");
  }
  ControllerStore store(db_path());
  store.Initialize();
  const auto plane = store.LoadPlane(plane_name);
  if (!plane.has_value()) {
    throw std::runtime_error("CreatePlan: unknown plane");
  }
  const nlohmann::json bundle = resolvePlanMetaData(plane_name, store);
  const auto staged = pair->StageDelegatedPlanMeta(plane_name, node_name(), bundle);
  nlohmann::json status = pair->BuildProxyPlanStatus(staged.plane_name, staged.sender_node);
  status["staged"] = nlohmann::json::object();
  status["staged"]["desired_generation"] = staged.desired_generation;
  status["staged"]["changed"] = staged.changed;
  status["staged"]["created"] = staged.created;
  status["staged"]["model_download"] = staged.model_download;
  RememberProxyPlanStatus(plane_name, status);
  if (!plane->delegated_on.empty()) {
    return;
  }
  const std::string mark = node_name().empty() ? std::string("unknown") : node_name();
  store.UpdatePlaneDelegatedOn(plane_name, mark);
}

// --- Integration-test helpers (real proxy + real websocket transport) ---

// Returns a free TCP port on loopback by briefly binding an acceptor to port 0.
int FindFreePort() {
  boost::asio::io_context io;
  boost::asio::ip::tcp::acceptor acceptor(
      io, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
  return static_cast<int>(acceptor.local_endpoint().port());
}

// A ControllerConnectorService that talks to the real ConnectorProxyServer over
// a real websocket session. Only the existing virtual seams are overridden:
// resolvePing() (no HTTP ping in-test) and isOverload() (a per-node flag).
// The real plan-send path (CreatePlanImpl / SendPlanMetaOnce) is NOT stubbed.
class IntegrationNode final : public ControllerConnectorService {
 public:
  IntegrationNode(const std::string& db_path, const std::string& node_name,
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

// RAII pump: drives the proxy + both nodes' io_contexts on one thread so the
// real websocket traffic flows while the test thread drives the HTTP route.
// Stops the pump and requests a proxy stop on destruction (safe on throw).
struct ProxyPump {
  ConnectorProxyServer* proxy = nullptr;
  // Hold shared_ptr copies of the nodes' io_contexts instead of calling
  // node->pull(): the pump thread may still be polling while a node is
  // destroyed, and polling a destroyed io_context would be a
  // use-after-free. The copies keep the contexts alive across the nodes'
  // destructors; polling a detached context afterwards is a harmless no-op.
  // (Session destructors are non-blocking, so the pump's lifetime relative
  // to the nodes no longer matters for correctness.)
  std::shared_ptr<boost::asio::io_context> context_a;
  std::shared_ptr<boost::asio::io_context> context_b;
  std::atomic<bool> running{true};
  std::thread thread;
  ProxyPump(ConnectorProxyServer* p, ControllerConnectorService* a,
            ControllerConnectorService* b)
      : proxy(p), context_a(a->ioContext()), context_b(b->ioContext()) {
    thread = std::thread([this] {
      while (running.load(std::memory_order_acquire)) {
        proxy->Pull();
        if (context_a) context_a->poll();
        if (context_b) context_b->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }
  ~ProxyPump() {
    running.store(false, std::memory_order_release);
    if (thread.joinable()) thread.join();
    if (proxy != nullptr) proxy->RequestStop();
  }
};
}  // namespace
int connector_server_tests() {
  TempDir temp;
  const std::string db_a = (temp.path / "node-a.sqlite").string();
  const std::string db_b = (temp.path / "node-b.sqlite").string();
  const std::string artifacts = (temp.path / "artifacts").string();
  fs::create_directories(artifacts);
  TestNodeConnectorService node_a(db_a, "node-a");
  TestNodeConnectorService node_b(db_b, "node-b");
  node_a.pair = &node_b;
  node_b.pair = &node_a;
  node_a.force_delegate_all = true;
  CommunicationHttpSupport support;
  CommunicationHttpService comm_a(support, node_a);
  CommunicationServiceHandler handler_a(comm_a);
  const std::string plane_name = "delegated-plan-1";
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes";
  request.body = nlohmann::json{{"plane_name", plane_name}}.dump();
  const auto intercepted = handler_a.TryHandle(db_a, artifacts, request);
  Expect(intercepted.has_value(), "create intercepted when overloaded");
  const auto response_body = nlohmann::json::parse(intercepted->body, nullptr, false);
  Expect(!response_body.is_discarded(), "delegation response valid JSON");
  Expect(response_body.value("delegated", false) == true, "response marked delegated");
  Expect(response_body.value("plane_name", "") == plane_name, "response plane name match");
  {
    ControllerStore store_b(db_b);
    store_b.Initialize();
    const auto plane_b = store_b.LoadPlane(plane_name);
    Expect(plane_b.has_value(), "plan created on neighbour node");
    Expect(plane_b->delegated_from == "node-a", "neighbour delegated_from sender");
    Expect(store_b.LoadDesiredState(plane_name).has_value(), "neighbour holds desired state");
  }
  {
    ControllerStore store_a(db_a);
    store_a.Initialize();
    const auto plane_a = store_a.LoadPlane(plane_name);
    Expect(plane_a.has_value(), "sender keeps local row");
    Expect(!plane_a->delegated_on.empty(), "sender marked delegated_on");
    Expect(node_a.IsDelegatedPlane(plane_name), "sender IsDelegatedPlane true");
    Expect(node_b.IsStagedForeignPlane(plane_name), "neighbour IsStagedForeignPlane true");
  }
  node_a.force_delegate_all = false;
  HttpRequest local_request;
  local_request.method = "POST";
  local_request.path = "/api/v1/planes";
  local_request.body = nlohmann::json{{"plane_name", "local-plan-2"}}.dump();
  const auto not_intercepted = handler_a.TryHandle(db_a, artifacts, local_request);
  Expect(!not_intercepted.has_value(), "create stays local when not overloaded");
  std::printf("connector plan delegation (create -> neighbour node): OK\n");
  return 0;


}

// Full in-process integration anchor: an overloaded node A receives a
// web-client plane-create over HTTP and must delegate it to neighbour node B
// over the real connector proxy / websocket transport, so the resulting plan +
// desired state land on node B. Red (failing) until the production
// pairing/delegation path is complete; green (passing) when it is.
int connector_delegation_integration_tests() {
  TempDir temp;
  unsetenv("NAIM_HOSTD_NODE_NAME");  // nodes must keep their exact test names
  const std::string db_a = (temp.path / "deleg-int-a.sqlite").string();
  const std::string db_b = (temp.path / "deleg-int-b.sqlite").string();
  const std::string artifacts = (temp.path / "deleg-int-artifacts").string();
  fs::create_directories(artifacts);

  const int proxy_port = FindFreePort();
  const int unused_listen_port = FindFreePort();  // distinct; proxy binds listen_proxy_port
  ConnectorRuntimeConfig config;
  config.listen_host = "127.0.0.1";
  config.listen_port = unused_listen_port;
  config.listen_proxy_port = proxy_port;
  ConnectorProxyServer proxy(config);
  Expect(proxy.Run() == 0, "integration: connector proxy started");

  // The pump outlives the nodes (destroyed last) so its thread never polls a
  // destroyed node io_context. Session destructors are non-blocking (they do
  // not perform a websocket close handshake), so teardown cannot deadlock
  // regardless of the exact destruction order.
  std::unique_ptr<ProxyPump> pump;
  IntegrationNode node_a(db_a, "node-a", proxy_port);
  IntegrationNode node_b(db_b, "node-b", proxy_port);
  node_a.set_overloaded(true);   // A is the overloaded node that must delegate
  node_b.set_overloaded(false);  // B is the free neighbour that receives
  node_a.run();
  node_b.run();

  pump = std::make_unique<ProxyPump>(&proxy, &node_a, &node_b);

  // Wait for the overload pair (A -> B) to be established over the real socket.
  const auto ready_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (node_a.status() != ControllerConnectorService::Ready &&
         std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  Expect(node_a.status() == ControllerConnectorService::Ready,
         "anchor: node-a reached Ready (overload pairing over real transport)");

  // Local upsert on A: create the plane row + desired state before delegating.
  node_a.SetLocalPlaneCreateExecutor(
      [](const std::string& db_path, const std::string&,
         const HttpRequest& request) {
        std::string requested = "local-create";
        try {
          const auto payload = nlohmann::json::parse(request.body, nullptr, false);
          if (payload.is_object()) {
            requested = payload.value("plane_name", requested);
            if (requested.empty()) {
              for (const char* key : {"desired_state", "desired_state_v2"}) {
                if (payload.contains(key) && payload.at(key).is_object()) {
                  requested = payload.at(key).value("plane_name", requested);
                }
              }
            }
          }
        } catch (...) {
        }
        naim::DesiredState state = naim::BuildDemoState();
        RenameDemoPlaneForTest(state, requested);
        state.plane_mode = naim::PlaneMode::Compute;
        ControllerStore store(db_path);
        store.Initialize();
        store.ReplaceDesiredState(state, 1);
        HttpResponse response;
        response.status_code = 200;
        response.content_type = "application/json";
        response.body =
            nlohmann::json{{"status", "ok"},
                           {"action", "create-plane"},
                           {"plane_name", state.plane_name}}
                .dump();
        response.headers["Content-Type"] = response.content_type;
        return response;
      });

  CommunicationHttpSupport support;
  CommunicationHttpService comm_a(support, node_a);
  CommunicationServiceHandler handler_a(comm_a);

  const std::string plane_name = "delegated-int-plan";
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes";
  request.body = nlohmann::json{{"plane_name", plane_name}}.dump();

  const auto intercepted = handler_a.TryHandle(db_a, artifacts, request);
  Expect(intercepted.has_value(), "anchor: plane-create intercepted for delegation");
  const auto response_body = nlohmann::json::parse(intercepted->body, nullptr, false);
  Expect(!response_body.is_discarded(), "anchor: delegation response valid JSON");
  Expect(response_body.value("delegated", false) == true,
         "anchor: response marked delegated");
  Expect(response_body.value("plane_name", "") == plane_name,
         "anchor: response plane name match");
  {
    ControllerStore store_b(db_b);
    store_b.Initialize();
    const auto plane_b = store_b.LoadPlane(plane_name);
    Expect(plane_b.has_value(), "anchor: plan created on neighbour node B");
    Expect(plane_b->delegated_from == "node-a",
           "anchor: B delegated_from sender node-a");
    Expect(store_b.LoadDesiredState(plane_name).has_value(),
           "anchor: B holds the delegated desired state");
    Expect(node_b.IsStagedForeignPlane(plane_name), "anchor: B IsStagedForeignPlane true");
  }
  {
    ControllerStore store_a(db_a);
    store_a.Initialize();
    const auto plane_a = store_a.LoadPlane(plane_name);
    Expect(plane_a.has_value(), "anchor: A keeps its local row");
    Expect(!plane_a->delegated_on.empty(), "anchor: A marked delegated_on");
    Expect(node_a.IsDelegatedPlane(plane_name), "anchor: A IsDelegatedPlane true");
  }
  std::printf("connector plane-create delegation (overload -> neighbour node B): OK\n");
  return 0;
}

// Regression guard for the delegated plane-create load seam.
//
// The delegation integration test pins node load via NAIM_LOAD_OVERRIDE
// instead of relying on real telemetry, because the machine's GPU may be
// genuinely busy (e.g. ~100%) and would otherwise make the "free" node look
// overloaded to the proxy and break the pairing. This test locks down the
// isOverload() override path so the seam cannot silently regress:
//   * forced high load  -> overloaded
//   * forced low load   -> free
//   * out-of-range values are clamped into [0, 1]
//   * an invalid (non-numeric) value is ignored and falls through to
//     NAIM_OVERLOAD / telemetry
//   * NAIM_OVERLOAD keeps working when no override is set (backward compat)
int connector_load_override_tests() {
  TempDir temp;
  const std::string db = (temp.path / "load-override.sqlite").string();
  unsetenv("NAIM_HOSTD_NODE_NAME");  // nodes must keep their exact test names

  // Restores the previous state of the named environment variable on scope
  // exit so the test never leaks its forced load into other tests.
  struct EnvGuard {
    const char* name;
    char* saved = nullptr;
    bool had = false;
    explicit EnvGuard(const char* n) : name(n) {
      saved = std::getenv(name);
      had = (saved != nullptr);
    }
    void set(const char* value) {
      if (value != nullptr) {
        ::setenv(name, value, 1);
      } else {
        ::unsetenv(name);
      }
    }
    ~EnvGuard() {
      if (had) {
        ::setenv(name, saved, 1);
      } else {
        ::unsetenv(name);
      }
    }
  };

  EnvGuard override_guard("NAIM_LOAD_OVERRIDE");
  EnvGuard overload_guard("NAIM_OVERLOAD");

  // 1. Forced high load (0.9 >= enter 0.85) -> overloaded.
  {
    override_guard.set("0.9");
    overload_guard.set(nullptr);
    TestNodeConnectorService svc(db, "node-a");
    Expect(svc.isOverload() == true, "NAIM_LOAD_OVERRIDE=0.9 -> isOverload true");
  }
  // 2. Forced low load (0.05 < enter 0.85) -> free.
  {
    override_guard.set("0.05");
    overload_guard.set(nullptr);
    TestNodeConnectorService svc(db, "node-b");
    Expect(svc.isOverload() == false, "NAIM_LOAD_OVERRIDE=0.05 -> isOverload false");
  }
  // 3. Out-of-range high (1.5) clamps to 1.0 -> overloaded.
  {
    override_guard.set("1.5");
    overload_guard.set(nullptr);
    TestNodeConnectorService svc(db, "node-c");
    Expect(svc.isOverload() == true,
           "NAIM_LOAD_OVERRIDE=1.5 clamped to 1.0 -> overloaded");
  }
  // 4. Out-of-range low (-1) clamps to 0.0 -> free.
  {
    override_guard.set("-1");
    overload_guard.set(nullptr);
    TestNodeConnectorService svc(db, "node-d");
    Expect(svc.isOverload() == false,
           "NAIM_LOAD_OVERRIDE=-1 clamped to 0.0 -> free");
  }
  // 5. Invalid (non-numeric) value is ignored -> falls through to NAIM_OVERLOAD.
  {
    override_guard.set("abc");
    overload_guard.set("1");
    TestNodeConnectorService svc(db, "node-e");
    Expect(svc.isOverload() == true,
           "NAIM_LOAD_OVERRIDE=abc (invalid) ignored -> NAIM_OVERLOAD=1 -> overloaded");
  }
  // 6. Backward compat: no override + NAIM_OVERLOAD=1 -> overloaded.
  {
    override_guard.set(nullptr);
    overload_guard.set("1");
    TestNodeConnectorService svc(db, "node-f");
    Expect(svc.isOverload() == true,
           "NAIM_OVERLOAD=1 (no override) -> overloaded");
  }

  std::printf("connector load override (NAIM_LOAD_OVERRIDE): OK\n");
  return 0;
}
