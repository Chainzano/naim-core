#include "naim/runtime/worker/worker_plane_gateway.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <httplib.h>

namespace {

using naim::worker::WorkerPlaneGateway;
using namespace std::chrono_literals;

constexpr auto kLoopback = "127.0.0.1";
constexpr auto kChat = "/v1/chat/completions";
constexpr auto kRequest = R"({"model":"fixture","max_tokens":8,"stream":true,"messages":[{"role":"user","content":"test"}]})";
constexpr auto kCheck = R"({"model":"fixture","max_tokens":8,"stream":false,"messages":[{"role":"user","content":"test"}]})";
constexpr auto kWrong = R"({"model":"wrong","max_tokens":8,"stream":true,"messages":[{"role":"user","content":"test"}]})";

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

int FreePort() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  Check(fd >= 0, "could not open a loopback socket");
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  const bool bound = bind(fd, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
      getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0;
  close(fd);
  Check(bound, "could not obtain a loopback port");
  return ntohs(address.sin_port);
}

void Expect(const httplib::Result& reply, int status) {
  Check(reply && reply->status == status, "unexpected response status");
}

class Upstream final {
 public:
  Upstream() {
    server_.Get("/health", [](const auto&, auto& response) {
      response.set_content(R"({"status":"ok"})", "application/json");
    });
    server_.Get("/slots", [](const auto&, auto& response) {
      response.set_content(R"([{"id":0,"is_processing":false,"n_ctx":4096}])", "application/json");
    });
    server_.Get("/v1/models", [](const auto&, auto& response) {
      response.set_content(R"({"data":[{"id":"fixture"}]})", "application/json");
    });
    const auto echo = [](const auto& request, auto& response) {
      response.set_content(request.body, "application/json");
    };
    server_.Post("/apply-template", echo);
    server_.Post("/tokenize", echo);
    server_.Post(kChat, [this](const auto& request, auto& response) {
      requests_++;
      if (request.body == kCheck) {
        response.set_content(R"({"usage":{"completion_tokens":1}})", "application/json");
        return;
      }
      if (cancel_test_) {
        for (int attempts = 0; attempts != 80 && !request.is_connection_closed(); ++attempts) {
          std::this_thread::sleep_for(25ms);
        }
        cancelled_ = request.is_connection_closed();
        return;
      }
      response.set_chunked_content_provider("text/event-stream",
        [this](std::size_t, httplib::DataSink& sink) {
          constexpr std::string_view first = "data: first\n\n";
          constexpr std::string_view done = "data: [DONE]\n\n";
          if (!sink.write(first.data(), first.size())) return false;
          for (int attempts = 0; attempts != 80 && !saw_first_; ++attempts) {
            std::this_thread::sleep_for(25ms);
          }
          if (!saw_first_ || !sink.write(done.data(), done.size())) return false;
          sink.done();
          return true;
        });
    });
    port_ = server_.bind_to_any_port(kLoopback);
    Check(port_ > 0, "could not bind upstream fixture");
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }

  ~Upstream() {
    server_.stop();
    thread_.join();
  }

  int port() const { return port_; }
  std::atomic<int> requests_{0};
  std::atomic<bool> saw_first_{false};
  std::atomic<bool> cancel_test_{false};
  std::atomic<bool> cancelled_{false};

 private:
  httplib::Server server_;
  int port_ = 0;
  std::thread thread_;
};

void StreamOnce(Upstream& upstream) {
  const int port = FreePort();
  WorkerPlaneGateway gateway(port, upstream.port(), "fixture");
  gateway.Start();
  httplib::Client client(kLoopback, port);
  const auto health = client.Get("/health");
  Expect(health, 200);
  Check(health->body == R"({"status":"ok"})", "gateway lost the health response");
  Expect(client.Get("/slots"), 200);
  Expect(client.Get("/v1/models"), 200);
  Expect(client.Post("/apply-template", "{}", "application/json"), 200);
  Expect(client.Post("/tokenize", "{}", "application/json"), 200);
  Expect(client.Get("/metrics"), 404);
  Expect(client.Post(kChat, kWrong, "application/json"), 400);
  Expect(client.Post(kChat, kCheck, "application/json"), 400);
  Check(upstream.requests_ == 0, "a refused request reached the engine");

  httplib::Request stream;
  stream.method = "POST";
  stream.path = kChat;
  stream.body = kRequest;
  stream.set_header("Content-Type", "application/json");
  std::string relay;
  stream.content_receiver = [&](const char* chunk, std::size_t size, std::size_t, std::size_t) {
    relay.append(chunk, size);
    if (relay.find("data: first") != std::string::npos) upstream.saw_first_ = true;
    return true;
  };
  Expect(client.send(stream), 200);
  Check(relay == "data: first\n\ndata: [DONE]\n\n", "stream frames changed or were buffered");
  Expect(client.Post(kChat, kRequest, "application/json"), 409);
  Check(upstream.requests_ == 1, "more than one generation reached the engine");
}

void CheckSelfTest(Upstream& upstream) {
  const int port = FreePort();
  WorkerPlaneGateway gateway(port, upstream.port(), "fixture", true);
  gateway.Start();
  httplib::Client client(kLoopback, port);
  Expect(client.Post(kChat, kRequest, "application/json"), 400);
  Expect(client.Post(kChat, kCheck, "application/json"), 200);
  Expect(client.Post(kChat, kCheck, "application/json"), 409);
}

void CancelBeforeFirstToken(Upstream& upstream) {
  const int port = FreePort();
  WorkerPlaneGateway gateway(port, upstream.port(), "fixture");
  gateway.Start();
  upstream.cancel_test_ = true;
  const auto prior = upstream.requests_.load();
  httplib::Client client(kLoopback, port);
  httplib::Request stream;
  stream.method = "POST";
  stream.path = kChat;
  stream.body = kRequest;
  stream.set_header("Content-Type", "application/json");
  std::thread caller([&] { (void)client.send(stream); });
  for (int attempts = 0; attempts != 80 && upstream.requests_ == prior; ++attempts) {
    std::this_thread::sleep_for(25ms);
  }
  client.stop();
  caller.join();
  for (int attempts = 0; attempts != 40 && !upstream.cancelled_; ++attempts) {
    std::this_thread::sleep_for(25ms);
  }
  Check(upstream.cancelled_, "the upstream did not see the downstream client leave");
}

}  // namespace

int main() {
  try {
    Upstream upstream;
    StreamOnce(upstream);
    CheckSelfTest(upstream);
    CancelBeforeFirstToken(upstream);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
