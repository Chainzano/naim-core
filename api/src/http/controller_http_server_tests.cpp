#include "naim/api/http/controller_http_server.h"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>

#include "local_server_test_support.h"

namespace {

using namespace std::chrono_literals;
using naim::controller::ControllerHttpServer;
using naim::test::LocalSocket;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("controller_http_server_tests: " + message);
  }
}

// A server in a thread. GET /wait gives its answer after Release.
class Server final {
 public:
  Server() {
    auto ready = ready_.get_future();
    served_ = std::async(std::launch::async, [this] {
      ControllerHttpServer::Deps deps;
      deps.handle_request = [this](const HttpRequest& request) { return Answer(request); };
      ControllerHttpServer::Config config;
      config.db_path = (folder_.Path() / "controller.sqlite").string();
      config.listen_host = "127.0.0.1";
      config.listen_port = port_;
      config.on_ready = [this] { ready_.set_value(); };
      return ControllerHttpServer(std::move(deps)).Serve(config, stop_.get_token());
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
  std::atomic<bool> released_{false};
  std::atomic<bool> waiting_{false};
  std::promise<void> ready_;
  std::future<int> served_;
};

constexpr const char* kWait = "GET /wait HTTP/1.1\r\n\r\n";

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

}  // namespace

int controller_http_server_tests() {
  TestIdleConnections();
  TestOpenRequest();
  TestLongRequest();
  std::cout << "controller http server tests passed\n";
  return 0;
}
