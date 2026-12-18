#include "naim/runtime/infer/http/local_http_server.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "naim/runtime/infer/runtime/infer_runtime_support.h"

namespace naim::infer {

namespace {

std::optional<UpstreamTarget> ResolveStaticReplicaUpstream(const RuntimeConfig& config) {
  if (config.replica_upstreams.empty()) {
    return std::nullopt;
  }
  static std::atomic<std::uint64_t> next_replica{0};
  const std::uint64_t slot = next_replica.fetch_add(1, std::memory_order_relaxed);
  const std::string& base_url =
      config.replica_upstreams[slot % config.replica_upstreams.size()];
  constexpr std::string_view kHttpPrefix = "http://";
  std::string authority =
      base_url.rfind(std::string(kHttpPrefix), 0) == 0 ? base_url.substr(kHttpPrefix.size()) : base_url;
  const std::size_t slash = authority.find('/');
  if (slash != std::string::npos) {
    authority = authority.substr(0, slash);
  }
  const std::size_t colon = authority.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= authority.size()) {
    return std::nullopt;
  }
  try {
    return UpstreamTarget{
        authority.substr(0, colon),
        std::stoi(authority.substr(colon + 1)),
    };
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace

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
  worker_ = std::thread([this]() { AcceptLoop(); });
}

void LocalHttpServer::Stop() {
  running_ = false;
  if (listen_fd_ >= 0) {
    shutdown(listen_fd_, SHUT_RDWR);
    close(listen_fd_);
    listen_fd_ = -1;
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

void LocalHttpServer::AcceptLoop() {
  running_ = true;
  while (running_ && !signal_service_.StopRequested()) {
    const int client_fd = accept(listen_fd_, nullptr, nullptr);
    if (client_fd < 0) {
      if (!running_) {
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      return;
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
}

void LocalHttpServer::HandleClient(int client_fd) {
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
        lease = affinity_router_.Acquire(
            runtime_support::RoutableReplicaUpstreams(config_), request.body);
        try {
          upstream = runtime_support::ParseUpstreamUrl(lease);
        } catch (const std::exception&) {
          upstream.reset();
        }
      }
      if (!upstream.has_value()) {
        upstream = runtime_support::ResolveRuntimeUpstreamTarget(config_);
      }
      const auto fallback_upstream =
          upstream.has_value() ? upstream : ResolveStaticReplicaUpstream(config_);
      bool proxied = false;
      std::string timings;
      try {
        proxied = fallback_upstream.has_value() &&
                  runtime_support::ProxyHttpRequest(
                      config_, client_fd, request_data, *fallback_upstream,
                      lease.empty() ? nullptr : &timings);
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
        if (fallback_upstream.has_value()) {
          std::cerr << " upstream=" << fallback_upstream->host << ":" << fallback_upstream->port;
        } else {
          std::cerr << " upstream=(unresolved)";
        }
        std::cerr << " replica_upstreams=" << config_.replica_upstreams.size();
        std::cerr << std::endl;
        runtime_support::SendErrorResponse(client_fd, 503, "upstream runtime is unavailable");
      }
    } else if (upstream_.has_value()) {
      if (!runtime_support::ProxyHttpRequest(config_, client_fd, request_data, *upstream_)) {
        runtime_support::SendErrorResponse(client_fd, 503, "upstream runtime is unavailable");
      }
    } else {
      if (runtime_support::RequestWantsStream(request)) {
        runtime_support::HandleStreamingChatRequest(client_fd, config_, request, engine_);
      } else {
        const SimpleResponse response =
            runtime_support::HandleLocalRequest(config_, request, service_name_, engine_);
        runtime_support::SendResponse(client_fd, response);
      }
    }
  } else {
    const int status_code =
        naim::core::BoundedHttpReadStatusCode(read_result.status);
    if (status_code != 0) {
      runtime_support::SendErrorResponse(client_fd, status_code,
                                         read_result.message);
    }
  }
  shutdown(client_fd, SHUT_RDWR);
  close(client_fd);
}

}  // namespace naim::infer
