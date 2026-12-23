#include "naim/runtime/infer/http/local_http_server.h"

#include <cerrno>
#include <exception>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/runtime/infer/runtime/infer_runtime_support.h"

namespace naim::infer {

std::optional<SimpleResponse> runtime_support::LocalHttpFailureResponse(
    std::exception_ptr error, bool response_started) {
  if (response_started || !error) {
    return std::nullopt;
  }
  try {
    std::rethrow_exception(error);
  } catch (const nlohmann::json::exception&) {
    return SimpleResponse{
        400, "application/json", R"({"status":"error","message":"invalid JSON request"})"};
  } catch (...) {
    return SimpleResponse{
        500, "application/json", R"({"status":"error","message":"internal inference error"})"};
  }
}

LocalHttpServer::LocalHttpServer(
    std::string host,
    int port,
    std::string service_name,
    const RuntimeConfig& config,
    LlamaLibraryEngine* engine,
    const InferSignalService& signal_service,
    bool dynamic_upstream,
    std::optional<UpstreamTarget> upstream)
    : host_(std::move(host)),
      port_(port),
      service_name_(std::move(service_name)),
      config_(config),
      engine_(engine),
      signal_service_(signal_service),
      dynamic_upstream_(dynamic_upstream),
      upstream_(std::move(upstream)) {}

LocalHttpServer::~LocalHttpServer() {
  Stop();
}

void LocalHttpServer::Start() {
  listen_fd_ = runtime_support::CreateListenSocket(host_, port_);
  running_ = true;
  worker_ = std::thread([this]() { AcceptLoop(); });
}

void LocalHttpServer::Stop() {
  running_ = false;
  if (listen_fd_ >= 0) {
    shutdown(listen_fd_, SHUT_RDWR);
  }
  if (worker_.joinable()) {
    worker_.join();
  }
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
}

void LocalHttpServer::AcceptLoop() {
  while (running_ && !signal_service_.StopRequested()) {
    const int client_fd = accept(listen_fd_, nullptr, nullptr);
    if (client_fd < 0) {
      if (running_ && errno == EINTR) {
        continue;
      }
      break;
    }
    if (!connection_limiter_.TryAcquire()) {
      runtime_support::SendErrorResponse(client_fd, 503,
                                         "too many concurrent connections");
      shutdown(client_fd, SHUT_RDWR);
      close(client_fd);
      continue;
    }
    std::thread([this, client_fd]() {
      naim::core::ActiveConnectionScope connection_scope(&connection_limiter_);
      HandleClient(client_fd);
    }).detach();
  }
  running_ = false;
}

void LocalHttpServer::HandleClient(int client_fd) noexcept {
  bool response_started = false;
  try {
    ServeClient(client_fd, response_started);
  } catch (...) {
    try {
      const auto response =
          runtime_support::LocalHttpFailureResponse(std::current_exception(), response_started);
      if (response) {
        runtime_support::SendResponse(client_fd, *response);
      }
    } catch (...) {
      // Close the connection if the worker cannot send an error response.
    }
  }
  shutdown(client_fd, SHUT_RDWR);
  close(client_fd);
}

void LocalHttpServer::ServeClient(int client_fd, bool& response_started) {
  const auto read_result = naim::core::ReadBoundedHttpRequest(
      client_fd, naim::core::BoundedHttpReadLimits{},
      [](const std::string &request_data) {
        const std::size_t headers_end = request_data.find("\r\n\r\n");
        if (headers_end == std::string::npos) {
          return std::size_t{0};
        }
        const HttpRequest partial =
            runtime_support::ParseHttpRequest(request_data);
        const auto content_length = partial.headers.find("content-length");
        const std::size_t body_bytes =
            content_length == partial.headers.end()
                ? 0
                : static_cast<std::size_t>(std::stoull(content_length->second));
        return headers_end + 4 + body_bytes;
      });
  if (read_result.status == naim::core::BoundedHttpReadStatus::complete) {
    const std::string &request_data = read_result.request_data;
    const HttpRequest request = runtime_support::ParseHttpRequest(request_data);
    if (dynamic_upstream_) {
      // A chat request goes to the replica that has its prompt prefix
      // (ReplicaAffinityRouter). Other requests take the replicas in turn.
      std::string lease;
      std::optional<UpstreamTarget> upstream;
      if (!config_.replica_upstreams.empty() && request.method == "POST" &&
          request.path.rfind("/v1/chat/completions", 0) == 0) {
        const auto snapshot = runtime_support::SnapshotReplicaHealth(config_);
        lease = affinity_router_.Acquire(snapshot.ready_upstreams, request.body);
        if (!lease.empty()) {
          try {
            upstream = runtime_support::ParseUpstreamUrl(lease);
          } catch (const std::exception&) {
            upstream.reset();
          }
        }
      } else {
        upstream = runtime_support::ResolveRuntimeUpstreamTarget(config_);
      }
      bool proxied = false;
      std::string timings;
      try {
        proxied = upstream.has_value() &&
                  runtime_support::ProxyHttpRequest(
                      config_, client_fd, request_data, *upstream,
                      lease.empty() ? nullptr : &timings, &response_started);
      } catch (...) {
        affinity_router_.Release(lease);
        throw;
      }
      // The measured prompt speed of the replica sets the cost of the next
      // routing decisions.
      if (const auto timing = timings.empty()
                                  ? std::nullopt
                                  : ReplicaAffinityRouter::ParseTimings(timings)) {
        affinity_router_.Observe(lease, request.body.size(), *timing);
      }
      affinity_router_.Release(lease);
      if (!proxied) {
        std::cerr << "[naim-infer] dynamic proxy failed path=" << request.path;
        if (upstream.has_value()) {
          std::cerr << " upstream=" << upstream->host << ":" << upstream->port;
        } else {
          std::cerr << " upstream=(unresolved)";
        }
        std::cerr << " replica_upstreams=" << config_.replica_upstreams.size();
        std::cerr << std::endl;
        if (!response_started) {
          response_started = true;
          runtime_support::SendErrorResponse(client_fd, 503, "upstream runtime is unavailable");
        }
      }
    } else if (upstream_.has_value()) {
      if (!runtime_support::ProxyHttpRequest(
              config_, client_fd, request_data, *upstream_, nullptr, &response_started) &&
          !response_started) {
        response_started = true;
        runtime_support::SendErrorResponse(client_fd, 503, "upstream runtime is unavailable");
      }
    } else {
      if (runtime_support::RequestWantsStream(request)) {
        response_started = true;
        runtime_support::HandleStreamingChatRequest(client_fd, config_, request, engine_);
      } else {
        const SimpleResponse response =
            runtime_support::HandleLocalRequest(config_, request, service_name_, engine_);
        response_started = true;
        runtime_support::SendResponse(client_fd, response);
      }
    }
  } else {
    const int status_code =
        naim::core::BoundedHttpReadStatusCode(read_result.status);
    if (status_code != 0) {
      response_started = true;
      runtime_support::SendErrorResponse(client_fd, status_code,
                                         read_result.message);
    }
  }
}

}  // namespace naim::infer
