#include "naim/connector/connector_server.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_network_manager.h"
#include "naim/connector/signal_handler.h"
#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace naim::connector_server {
namespace {
using Json = nlohmann::json;
using Network = naim::controller::ControllerNetworkManager;
using Support = naim::controller::ControllerHttpServerSupport;
Json Routes(const std::string &file) {
  if (file.empty())
    return Json::array();
  std::ifstream input(file, std::ios::binary);
  if (!input)
    throw std::runtime_error("Cannot open the local Connector route file.");
  input.seekg(0, std::ios::end);
  if (input.tellg() > 256 * 1024)
    throw std::runtime_error("The Connector route file is too large.");
  input.seekg(0);
  return Json::parse(input);
}
HttpResponse Reply(int status, const Json &value) {
  return {status,
          "application/json",
          value.dump(),
          {{"Cache-Control", "no-store"}}};
}
} // namespace

ConnectorServer::ConnectorServer(ConnectorRuntimeConfig config)
    : config_(std::move(config)),
      relay_(std::make_unique<ConnectorRelay>(Routes(config_.routes_file),
                                              config_.db_path,
                                              config_.status_history_limit)) {}

ConnectorServer::~ConnectorServer() {
  RequestStop();
  workers_.clear();
}

void ConnectorServer::RequestStop() { stop_requested_ = true; }

int ConnectorServer::Run() {
  SignalHandler::Install(stop_requested_);
  listen_fd_ =
      Network::CreateListenSocket(config_.listen_host, config_.listen_port);
  try {
    while (!stop_requested_) {
      naim::platform::PollFd state{};
      state.fd = listen_fd_;
      state.events = POLLIN;
      const int polled = naim::platform::Poll(&state, 1, 100);
      if (polled <= 0)
        continue;
      const auto socket = accept(listen_fd_, nullptr, nullptr);
      if (!naim::platform::IsSocketValid(socket))
        continue;
      if (!connections_.TryAcquire()) {
        Network::SendHttpResponse(socket,
                                  Reply(503, {{"error", "relay_busy"}}));
        Network::ShutdownAndCloseSocket(socket);
        continue;
      }
      std::erase_if(workers_,
                    [](const Worker &worker) { return worker.done->load(); });
      const auto done = std::make_shared<std::atomic<bool>>(false);
      workers_.push_back({done, std::jthread([this, socket, done] {
                            HandleNode(socket);
                            done->store(true);
                          })});
    }
  } catch (...) {
    Network::ShutdownAndCloseSocket(listen_fd_);
    listen_fd_ = naim::platform::kInvalidSocket;
    throw;
  }
  Network::ShutdownAndCloseSocket(listen_fd_);
  listen_fd_ = naim::platform::kInvalidSocket;
  return 0;
}

void ConnectorServer::HandleNode(naim::platform::SocketHandle socket) {
  const naim::core::ActiveConnectionScope connection(&connections_);
  struct Close {
    naim::platform::SocketHandle socket;
    ~Close() { Network::ShutdownAndCloseSocket(socket); }
  } close{socket};
  try {
    naim::core::BoundedHttpReadLimits limits;
    limits.max_header_bytes = 16384;
    limits.max_request_bytes = 6 * 1024 * 1024 + 16384;
    limits.idle_timeout = std::chrono::seconds(5);
    limits.total_timeout = std::chrono::seconds(10);
    const auto read = naim::core::ReadBoundedHttpRequest(
        socket, limits, Support::ExpectedRequestBytes);
    if (read.status != naim::core::BoundedHttpReadStatus::complete) {
      const auto status = naim::core::BoundedHttpReadStatusCode(read.status);
      if (status)
        Network::SendHttpResponse(
            socket, Reply(status, {{"error", "invalid_request"}}));
      return;
    }
    const auto request = Support::ParseHttpRequest(read.request_data);
    if (request.method == "GET" &&
        (request.path == "/ping" || request.path == "/health")) {
      Network::SendHttpResponse(socket, Reply(200, {{"ready", true}}));
      return;
    }
    if (request.method != "POST" ||
        request.path != "/api/v1/delegation/exchange") {
      Network::SendHttpResponse(socket, Reply(404, {{"error", "not_found"}}));
      return;
    }
    const auto response = relay_->Forward(Json::parse(request.body));
    Network::SendHttpResponse(socket, Reply(200, response));
  } catch (const std::exception &) {
    Network::SendHttpResponse(
        socket, Reply(403, {{"error", "approved_signed_nodes_required"}}));
  }
}
} // namespace naim::connector_server
