#include "naim/runtime/worker/worker_plane_gateway.h"

#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace naim::worker {
namespace {

using namespace std::chrono_literals;
using nlohmann::json;

constexpr auto kLoopback = "127.0.0.1";
constexpr auto kJson = "application/json";
constexpr auto kEventStream = "text/event-stream";
constexpr std::size_t kMaxRequestBytes = 512 * 1024;
constexpr std::size_t kMaxJsonBytes = 256 * 1024;
constexpr std::size_t kMaxStreamBytes = 2 * 1024 * 1024;

void Refuse(httplib::Response& response, int status, const char* message) {
  response.status = status;
  response.set_content(json{{"error", {{"message", message}}}}.dump(), kJson);
}

bool HasContentType(const httplib::Response& response, std::string_view expected) {
  const auto content_type = response.get_header_value("Content-Type");
  return content_type == expected ||
      (content_type.starts_with(expected) && content_type[expected.size()] == ';');
}

httplib::Request EngineRequest(const httplib::Request& request) {
  httplib::Request upstream;
  upstream.method = request.method;
  upstream.path = request.path;
  if (request.method == "POST") {
    upstream.body = request.body;
    upstream.set_header("Content-Type", kJson);
  }
  return upstream;
}

}  // namespace

class WorkerPlaneGateway::Impl final {
 public:
  Impl(int listen_port, int upstream_port, std::string alias, bool self_test)
      : listen_port_(listen_port), upstream_port_(upstream_port),
        alias_(std::move(alias)), self_test_(self_test) {
    if (listen_port_ < 1 || listen_port_ > 65535 ||
        upstream_port_ < 1 || upstream_port_ > 65535 ||
        listen_port_ == upstream_port_ || alias_.empty()) {
      throw std::invalid_argument("invalid NAIM plane gateway ports or alias");
    }

    server_.set_payload_max_length(kMaxRequestBytes);
    server_.set_keep_alive_max_count(1);
    server_.set_read_timeout(3s);
    server_.set_write_timeout(3s);
    server_.set_tcp_nodelay(true);
    // A fresh job uses the same port after the previous gateway closes.
    // On Linux its completed connections can still be in TIME_WAIT.
    server_.set_socket_options([](socket_t fd) {
      const int reuse = 1;
      if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
        close(fd);
        throw std::runtime_error("could not configure the NAIM plane gateway socket");
      }
    });
    server_.new_task_queue = [] { return new httplib::ThreadPool(4, 16); };
    server_.set_pre_routing_handler([](const auto& req, auto& res) {
      if (req.remote_addr != kLoopback || req.local_addr != kLoopback) {
        Refuse(res, 403, "NAIM plane gateway requires loopback");
        return httplib::Server::HandlerResponse::Handled;
      }
      if (req.target != req.path || (req.method != "GET" && req.method != "POST")) {
        Refuse(res, 404, "NAIM plane route unavailable");
        return httplib::Server::HandlerResponse::Handled;
      }
      return httplib::Server::HandlerResponse::Unhandled;
    });

    const auto json_request = [this](const auto& req, auto& res) {
      ForwardJson(EngineRequest(req), res, 3s);
    };
    server_.Get("/health", json_request);
    server_.Get("/slots", json_request);
    server_.Get("/v1/models", json_request);
    server_.Post("/apply-template", json_request);
    server_.Post("/tokenize", json_request);
    server_.Post("/v1/chat/completions", [this](const auto& req, auto& res) {
      Generate(req, res);
    });
  }

  void Start() {
    if (thread_.joinable() || stopping_ || !server_.bind_to_port(kLoopback, listen_port_)) {
      throw std::runtime_error("could not bind the NAIM plane gateway");
    }
    thread_ = std::thread([this] {
      server_.listen_after_bind();
      exited_ = true;
    });
    while (!server_.is_running() && !exited_) {
      std::this_thread::sleep_for(1ms);
    }
    if (exited_) throw std::runtime_error("NAIM plane gateway stopped before startup");
  }

  void Stop() noexcept {
    stopping_ = true;
    if (thread_.joinable()) {
      server_.stop();
      thread_.join();
    }
  }

 private:
  void ConfigureClient(httplib::Client& client, std::chrono::seconds timeout) const {
    client.set_connection_timeout(1s);
    client.set_read_timeout(timeout);
    client.set_write_timeout(3s);
    client.set_max_timeout(timeout);
    client.set_tcp_nodelay(true);
    client.set_follow_location(false);
  }

  void ForwardJson(httplib::Request upstream, httplib::Response& response,
                   std::chrono::seconds timeout, std::function<bool()> closed = {}) {
    httplib::Client client(kLoopback, upstream_port_);
    ConfigureClient(client, timeout);
    std::string body;
    upstream.content_receiver = [&body](const char* chunk, std::size_t size, std::size_t,
                                        std::size_t) {
      if (size > kMaxJsonBytes - body.size()) return false;
      body.append(chunk, size);
      return true;
    };
    const auto result = closed ? SendCancellable(client, upstream, closed) : client.send(upstream);
    if (!result || !HasContentType(*result, kJson)) {
      Refuse(response, 502, "NAIM inference service did not return JSON");
      return;
    }
    if (result->status < 200 || result->status >= 300) {
      Refuse(response, result->status >= 400 && result->status <= 599 ? result->status : 502,
             "NAIM inference service rejected the request");
      return;
    }
    response.status = result->status;
    response.set_content(std::move(body), kJson);
  }

  // Interrupt a blocked upstream read even if the downstream client leaves
  // before the first token. The monitor stops before the upstream client goes out of scope.
  httplib::Result SendCancellable(httplib::Client& client, const httplib::Request& upstream,
                                  const std::function<bool()>& closed) {
    if (stopping_ || closed()) return httplib::Result{nullptr, httplib::Error::Canceled};
    std::jthread monitor([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (stopping_ || closed()) {
          client.stop();
        }
        std::this_thread::sleep_for(25ms);
      }
    });
    return client.send(upstream);
  }

  void Generate(const httplib::Request& request, httplib::Response& response) {
    const auto body = json::parse(request.body, nullptr, false);
    const auto model = body.find("model");
    const auto stream = body.find("stream");
    const auto limit = body.find("max_tokens");
    const auto messages = body.find("messages");
    const auto count = body.find("n");
    if (!body.is_object() || model == body.end() || *model != alias_ ||
        stream == body.end() || !stream->is_boolean() || stream->get<bool>() == self_test_ ||
        limit == body.end() || !limit->is_number_integer() || *limit < 1 || *limit > 512 ||
        (self_test_ && *limit != 8) ||
        (count != body.end() && (!count->is_number_integer() || *count != 1)) ||
        messages == body.end() || !messages->is_array() || messages->empty()) {
      Refuse(response, 400, "Invalid generation request for the NAIM plane");
      return;
    }
    if (generated_.exchange(true)) {
      Refuse(response, 409, "NAIM plane already used its generation");
      return;
    }
    auto upstream = EngineRequest(request);
    if (self_test_) {
      ForwardJson(std::move(upstream), response, 60s, request.is_connection_closed);
      return;
    }
    response.set_header("Cache-Control", "no-store");
    response.set_chunked_content_provider(kEventStream,
      [this, upstream = std::move(upstream), closed = request.is_connection_closed]
      (std::size_t, httplib::DataSink& sink) mutable {
        httplib::Client client(kLoopback, upstream_port_);
        ConfigureClient(client, 120s);
        upstream.response_handler = [](const httplib::Response& headers) {
          return headers.status == 200 && HasContentType(headers, kEventStream);
        };
        std::size_t bytes = 0;
        upstream.content_receiver = [&](const char* chunk, std::size_t size, std::size_t,
                                         std::size_t) {
          if (stopping_ || size > kMaxStreamBytes - bytes || !sink.is_writable()) return false;
          bytes += size;
          return sink.write(chunk, size);
        };
        const auto result = SendCancellable(client, upstream, closed);
        if (!result) return false;
        sink.done();
        return true;
      });
  }

  const int listen_port_;
  const int upstream_port_;
  const std::string alias_;
  const bool self_test_;
  std::atomic<bool> generated_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> exited_{false};
  httplib::Server server_;
  std::thread thread_;
};

WorkerPlaneGateway::WorkerPlaneGateway(int listen_port, int upstream_port, std::string alias,
                                      bool self_test)
    : impl_(std::make_unique<Impl>(listen_port, upstream_port, std::move(alias), self_test)) {}

WorkerPlaneGateway::~WorkerPlaneGateway() {
  Stop();
}

void WorkerPlaneGateway::Start() {
  impl_->Start();
}

void WorkerPlaneGateway::Stop() noexcept {
  impl_->Stop();
}

}  // namespace naim::worker
