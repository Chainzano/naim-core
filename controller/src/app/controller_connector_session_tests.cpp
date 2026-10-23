// Unit tests for ProxyAsyncSession (the client-side websocket session used by
// ControllerConnectorService). The reconnection machinery depends on Start()
// reporting connect/handshake failures back to the owner's error callback —
// without that, ControllerConnectorService::Reconnect is never triggered after
// a proxy restart. Covered here:
//   1. a failed async_connect is reported as an error carrying the session
//      itself as sender (owner matches it against the current session and
//      schedules the reconnect);
//   2. a failed websocket handshake (peer drops the TCP connection) is
//      reported the same way;
//   3. the happy path: connect + handshake + a full message round trip
//      through the real ConnectorProxyServer, with no spurious errors.
#include <app/controller_connector_session.h>

#include <connector_proxy_server.h>

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>

namespace {

namespace asio = boost::asio;
using naim::Session;
using naim::controller::ProxyAsyncSession;
using naim::connector_server::ConnectorProxyServer;
using naim::connector_server::ConnectorRuntimeConfig;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Returns a free TCP port on loopback by briefly binding an acceptor to port 0.
// The port is not listened on afterwards, which makes it a reliable
// "connection refused" target for the connect-failure test.
int FindFreePort() {
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(
      io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  return static_cast<int>(acceptor.local_endpoint().port());
}

asio::ip::tcp::resolver::results_type ResolveLoopbackPort(int port) {
  asio::io_context io;
  asio::ip::tcp::resolver resolver(io);
  return resolver.resolve("127.0.0.1", std::to_string(port));
}

// Records what the session's message/error callbacks observed.
struct SessionProbe {
  std::atomic<int> error_count{0};
  boost::system::error_code last_error{};
  std::weak_ptr<Session> last_error_sender;
  std::atomic<int> message_count{0};
  nlohmann::json last_message = nlohmann::json::object();
};

// 1. A connect failure must reach the owner's error callback with the session
//    as sender, so the owner can trigger Reconnect for the CURRENT session
//    only (stale sessions are ignored via the sender comparison).
void TestConnectFailureReportedToOwner() {
  asio::io_context io;
  SessionProbe probe;
  auto session = std::make_shared<ProxyAsyncSession>(
      asio::ip::tcp::socket(io),
      [](const nlohmann::json&, const std::weak_ptr<Session>&) {},
      [&probe](const boost::system::error_code& ec,
               const std::weak_ptr<Session>& sender) {
        probe.error_count.fetch_add(1);
        probe.last_error = ec;
        probe.last_error_sender = sender;
      });

  session->Start(ResolveLoopbackPort(FindFreePort()));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (probe.error_count.load() == 0 &&
         std::chrono::steady_clock::now() < deadline) {
    io.poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  Expect(probe.error_count.load() >= 1,
         "connect failure is reported to the owner error callback");
  Expect(probe.last_error == boost::asio::error::connection_refused,
         "connect failure carries the connection_refused error code");
  Expect(probe.last_error_sender.lock() != nullptr,
         "connect failure sender is a live session");
  Expect(probe.last_error_sender.lock() == session,
         "connect failure sender is the session itself (owner can match it "
         "against the current session)");
}

// 2. A handshake failure (the peer accepts the TCP connection and drops it
//    before answering the websocket upgrade) must also reach the owner's
//    error callback — otherwise the owner would wait for a message that never
//    comes and never reconnect.
void TestHandshakeFailureReportedToOwner() {
  asio::io_context io;

  // Accept the incoming TCP connection and drop it immediately: the client's
  // websocket handshake can never complete.
  asio::ip::tcp::acceptor acceptor(
      io, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
  const int port = acceptor.local_endpoint().port();
  std::thread dropper([&io, &acceptor] {
    boost::system::error_code ec;
    asio::ip::tcp::socket peer(io);
    acceptor.accept(peer, ec);
    peer.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
    peer.close(ec);
  });

  SessionProbe probe;
  auto session = std::make_shared<ProxyAsyncSession>(
      asio::ip::tcp::socket(io),
      [](const nlohmann::json&, const std::weak_ptr<Session>&) {},
      [&probe](const boost::system::error_code& ec,
               const std::weak_ptr<Session>& sender) {
        probe.error_count.fetch_add(1);
        probe.last_error = ec;
        probe.last_error_sender = sender;
      });

  session->Start(ResolveLoopbackPort(port));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (probe.error_count.load() == 0 &&
         std::chrono::steady_clock::now() < deadline) {
    io.poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  dropper.join();

  Expect(probe.error_count.load() >= 1,
         "handshake failure is reported to the owner error callback");
  Expect(probe.last_error.value() != 0,
         "handshake failure carries a non-zero error code");
  Expect(probe.last_error_sender.lock() == session,
         "handshake failure sender is the session itself");
}

// 3. Happy path against the real ConnectorProxyServer: Start() must complete
//    connect + handshake and enter the read loop, and a status message must
//    come back as a proxystatus push — proving the session is fully duplex.
void TestRoundTripThroughRealProxy() {
  const int proxy_port = FindFreePort();
  ConnectorRuntimeConfig config;
  config.listen_host = "127.0.0.1";
  config.listen_port = FindFreePort();
  config.listen_proxy_port = proxy_port;
  ConnectorProxyServer proxy(config);
  Expect(proxy.Run() == 0, "round trip: connector proxy started");

  asio::io_context io;
  SessionProbe probe;
  auto session = std::make_shared<ProxyAsyncSession>(
      asio::ip::tcp::socket(io),
      [&probe](const nlohmann::json& message, const std::weak_ptr<Session>&) {
        probe.message_count.fetch_add(1);
        probe.last_message = message;
      },
      [&probe](const boost::system::error_code& ec,
               const std::weak_ptr<Session>&) {
        probe.error_count.fetch_add(1);
        probe.last_error = ec;
      });

  session->Start(ResolveLoopbackPort(proxy_port));

  const nlohmann::json status_message = {
      {"type", "status"},
      {"node_name", "round-trip-node"},
      {"load", 0.1},
      {"ping", 1},
  };

  // PlanToWrite is a no-op until the websocket is open, so it is safe to call
  // it from the pump loop: the first call after the handshake completes is the
  // one the proxy actually receives and answers.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool got_response = false;
  while (std::chrono::steady_clock::now() < deadline) {
    proxy.Pull();
    io.poll();
    session->PlanToWrite(status_message);
    if (probe.message_count.load() > 0) {
      got_response = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  Expect(got_response,
         "round trip: the status message came back from the real proxy");
  Expect(probe.last_message.value("type", "") == "proxystatus",
         "round trip: the response is a proxystatus push");
  Expect(probe.last_message.value("has_pair", true) == false,
         "round trip: a single node has no pair");
  Expect(probe.error_count.load() == 0,
         "round trip: a healthy session produces no spurious errors");

  proxy.RequestStop();
}


}  // namespace

int controller_connector_session_tests() {
  TestConnectFailureReportedToOwner();
  TestHandshakeFailureReportedToOwner();
  TestRoundTripThroughRealProxy();
  std::printf("controller connector session (reconnect error reporting): OK\n");
  return 0;
}
