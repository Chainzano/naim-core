#include "naim/api/http/controller_http_server.h"

#include <fcntl.h>
#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>

#include "local_server_test_support.h"
#include "request_read_deadline.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/http/controller_network_manager.h"
#include "naim/http/scoped_interaction_client_cancellation.h"

namespace {

using namespace std::chrono_literals;
using naim::HttpRequest;
using naim::HttpResponse;
using naim::ScopedInteractionClientCancellation;
using naim::controller::ControllerHttpServer;
using naim::test::LocalSocket;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("controller_http_server_tests: " + message);
  }
}

// A server in a thread. GET /wait gives its answer after Release. An office
// stream waits for an office that does not answer, and a chat stream throws.
class Server final {
 public:
  Server() {
    auto ready = ready_.get_future();
    served_ = std::async(std::launch::async, [this] {
      ControllerHttpServer::Deps deps;
      deps.handle_request = [this](const HttpRequest& request) { return Answer(request); };
      deps.authorize_stream = [](const HttpRequest&) { return std::nullopt; };
      deps.build_event_payload_item = [](const naim::EventRecord&) { return nlohmann::json(); };
      deps.stream_plane_office_sse = [this](int client, const std::string&, const HttpRequest&) {
        WaitForOffice(client);
      };
      deps.stream_plane_interaction_sse = [](int, const std::string&, const HttpRequest&) {
        throw std::runtime_error("the stream failed");
      };
      ControllerHttpServer::Config config;
      config.db_path = (folder_.Path() / "controller.sqlite").string();
      config.listen_host = "127.0.0.1";
      config.listen_port = port_;
      config.on_ready = [this] { ready_.set_value(); };
      return ControllerHttpServer(std::move(deps), telemetry_).Serve(config, stop_.get_token());
    });
    Expect(ready.wait_for(30s) == std::future_status::ready, "the server does not start");
  }
  ~Server() {
    Release();
    Stop();
  }
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  void Connect(const LocalSocket& client, const std::string& text) const {
    Expect(client.Connect(port_), "the server does not listen");
    client.Send(text);
  }
  bool TryConnect(const LocalSocket& client) const { return client.Connect(port_); }
  // The server accepted all connections from before this request.
  void Pass() const {
    const LocalSocket client;
    Connect(client, "GET /now HTTP/1.1\r\n\r\n");
    Expect(client.ReadAll(5s).contains("200 OK"), "the server does not answer");
  }
  void WaitForRequest() const {
    for (int step = 0; step < 500 && !waiting_; ++step) {
      std::this_thread::sleep_for(10ms);
    }
    Expect(waiting_, "the request does not start");
  }
  void Stop() { stop_.request_stop(); }
  void Release() { released_ = true; }
  bool Waiting() const { return waiting_; }
  bool Ended(std::chrono::milliseconds time) const {
    return served_.wait_for(time) == std::future_status::ready;
  }

 private:
  void WaitForOffice(int client) {
    const LocalSocket office;
    waiting_ = true;
    try {
      ScopedInteractionClientCancellation::WaitForRead(office.Listen());
    } catch (const std::runtime_error&) {
      waiting_ = false;
    }
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client);
  }
  HttpResponse Answer(const HttpRequest& request) {
    if (request.path == "/wait") {
      waiting_ = true;
      while (!released_) {
        std::this_thread::sleep_for(10ms);
      }
      waiting_ = false;
    }
    HttpResponse response;
    response.body = "{}";
    return response;
  }

  const naim::test::TemporaryFolder folder_;
  const int port_ = LocalSocket::FreePort();
  std::stop_source stop_;
  naim::controller::TelemetryLiveStore telemetry_;
  std::atomic<bool> released_{false};
  std::atomic<bool> waiting_{false};
  std::promise<void> ready_;
  std::future<int> served_;
};

constexpr const char* kWait = "GET /wait HTTP/1.1\r\n\r\n";

void TestReadDeadline() {
  using naim::controller::RequestReadDeadline;
  const RequestReadDeadline::Time start{};
  RequestReadDeadline deadline(start);
  Expect(deadline.Until(false) == start + 15s, "the initial idle limit changed");
  deadline.Progress(start + 12s);
  Expect(deadline.Until(false) == start + 27s, "header progress must reset the idle clock");
  deadline.Progress(start + 24s);
  Expect(deadline.Until(false) == start + 30s, "progress extended the header deadline");
  Expect(deadline.Until(true) == start + 39s, "the body must retain the idle limit");
  for (int seconds = 36; seconds < 120; seconds += 12) {
    deadline.Progress(start + std::chrono::seconds(seconds));
  }
  Expect(deadline.Until(true) == start + 120s, "progress extended the total read deadline");
}

void TestIdleConnections() {
  Server server;
  const LocalSocket silent;
  server.Connect(silent, "");
  const LocalSocket incomplete;
  server.Connect(incomplete, "GET /now HTTP/1.1\r\n");
  server.Pass();
  server.Stop();
  Expect(server.Ended(2s), "a connection without a request delays the stop");
}

void TestOpenRequest() {
  Server server;
  const LocalSocket client;
  server.Connect(client, kWait);
  server.WaitForRequest();
  server.Stop();
  Expect(!server.Ended(500ms), "the server does not wait for an open request");
  server.Release();
  Expect(client.ReadAll(5s).contains("200 OK"), "an open request has no answer");
  Expect(server.Ended(2s), "the server does not stop after the last answer");
}

// The server cuts the connection, but it does not leave the request behind.
void TestLongRequest() {
  Server server;
  const LocalSocket client;
  server.Connect(client, kWait);
  server.WaitForRequest();
  server.Stop();
  Expect(client.ReadAll(6s).empty(), "a request that does not end has an answer");
  Expect(!server.Ended(500ms) && server.Waiting(), "a request lives longer than the server");
  server.Release();
  Expect(server.Ended(2s) && !server.Waiting(), "the server does not stop after the request");
}

void TestStreamNumbers() {
  Server server;
  const auto answer = [&](const std::string& path, const std::string& header = "") {
    const LocalSocket client;
    server.Connect(client, "GET " + path + " HTTP/1.1\r\n" + header + "\r\n");
    return client.ReadAll(5s);
  };
  for (const auto* path :
       {"/api/v1/events/stream?limit=x", "/api/v1/events/stream?since_id=99999999999",
        "/api/v1/live/stream?since_id=1x", "/api/v1/live/stream?since_sequence=-1",
        "/api/v1/telemetry/stream?since_sequence=99999999999999999999"}) {
    const auto refused = answer(path);
    Expect(refused.contains(" 400 ") && refused.contains("whole numbers") &&
               !refused.contains("text/event-stream"),
           std::string(path) + " gives " + refused);
  }
  for (const auto* path :
       {"/api/v1/events/stream", "/api/v1/live/stream", "/api/v1/telemetry/stream"}) {
    Expect(answer(path, "Last-Event-ID: one\r\n").contains(" 400 "),
           std::string(path) + " accepts a wrong Last-Event-ID");
  }
  const LocalSocket client;
  server.Connect(client,
                 "GET /api/v1/events/stream?limit=5 HTTP/1.1\r\nLast-Event-ID: 7\r\n\r\n");
  server.Pass();
  server.Stop();
  Expect(client.ReadAll(5s).contains("text/event-stream"), "a correct stream does not start");
}

void TestFailedStream() {
  Server server;
  const LocalSocket client;
  server.Connect(client,
                 "POST /api/v1/planes/a/interaction/chat/completions/stream HTTP/1.1\r\n"
                 "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}");
  Expect(client.ReadAll(5s).empty(), "a stream that failed has an answer");
  server.Pass();
}

void TestOfficeStream() {
  Server server;
  const LocalSocket client;
  server.Connect(client, "GET /api/v1/planes/a/office/stream HTTP/1.1\r\n\r\n");
  server.WaitForRequest();
  server.Stop();
  Expect(server.Ended(2s), "the stop waits for the office");
}

// No more files can be open: the server accepts the client later.
void TestFullFileTable() {
  Server server;
  const LocalSocket client;
  rlimit before{};
  getrlimit(RLIMIT_NOFILE, &before);
  const int next = fcntl(0, F_DUPFD, 0);
  Expect(next > 0, "no free handle");
  close(next);
  auto full = before;
  full.rlim_cur = static_cast<rlim_t>(next);
  setrlimit(RLIMIT_NOFILE, &full);
  const bool connected = server.TryConnect(client);
  const bool ended = server.Ended(500ms);
  setrlimit(RLIMIT_NOFILE, &before);
  Expect(connected && !ended, "a full file table ends the server");
  client.Send("GET /now HTTP/1.1\r\n\r\n");
  Expect(client.ReadAll(5s).contains("200 OK"), "the client gets no answer");
}

}  // namespace

int controller_http_server_tests() {
  TestReadDeadline();
  TestIdleConnections();
  TestOpenRequest();
  TestLongRequest();
  TestStreamNumbers();
  TestFailedStream();
  TestOfficeStream();
  TestFullFileTable();
  std::cout << "controller http server tests passed\n";
  return 0;
}
