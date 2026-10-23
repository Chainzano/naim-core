#include <connector_server.h>
#include <signal_handler.h>
#include <infra/controller_network_manager.h>
#include "http/controller_http_server_support.h"
#include <thread>
#include <naim/state/state_json_runtime_codecs.h>

namespace naim {
namespace connector_server {


ConnectorServer::ApiError::ApiError(int status, std::string code, std::string message)
  : std::runtime_error(std::move(message)), status_(status), code_(std::move(code)) {}

ConnectorServer::ConnectorServer(ConnectorRuntimeConfig config)
  : config_(config), proxy_(config) {
}

ConnectorServer::~ConnectorServer() {
  proxy_.RequestStop();
  RequestStop();
}

int ConnectorServer::Run() {
  SignalHandler::Install(stop_requested_);

  listen_fd_ = naim::controller::ControllerNetworkManager::CreateListenSocket(
    config_.listen_host,
    config_.listen_port);

  proxy_.Run();

  try {

    AcceptLoop();
  } catch (...) {
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
    listen_fd_ = naim::platform::kInvalidSocket;
    throw;
  }

  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
  listen_fd_ = naim::platform::kInvalidSocket;
  return 0;
}

void ConnectorServer::RequestStop() {
  const bool was_requested = stop_requested_.exchange(true);
  if (!was_requested && naim::platform::IsSocketValid(listen_fd_)) {
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
    proxy_.RequestStop();
  }
}

void ConnectorServer::AcceptLoop() {
  while (!stop_requested_.load()) {

    proxy_.Pull();

    naim::platform::PollFd fd_state{};
    fd_state.fd = listen_fd_;
    fd_state.events = POLLIN;

    // poxy server pull integration

    const int poll_result = naim::platform::Poll(&fd_state, 1, 250);
    if (poll_result < 0) {
      if (stop_requested_.load() || naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      throw std::runtime_error(
        "poll failed: " + naim::controller::ControllerNetworkManager::SocketErrorMessage());
    }
    if (poll_result == 0 || (fd_state.revents & POLLIN) == 0) {
      continue;
    }

    const auto client_fd = accept(listen_fd_, nullptr, nullptr);
    if (!naim::platform::IsSocketValid(client_fd)) {
      if (stop_requested_.load() || naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      throw std::runtime_error(
        "accept failed: " + naim::controller::ControllerNetworkManager::SocketErrorMessage());
    }
    std::thread(&ConnectorServer::HandleNode, this, client_fd).detach();
  }
}

void ConnectorServer::HandleNode(naim::platform::SocketHandle client_fd)
{
  std::string request_data;
  std::array<char, 8192> buffer{};
  std::size_t expected_request_bytes = 0;
  while (true) {
    const ssize_t read_count = recv(client_fd, buffer.data(), buffer.size(), 0);
    if (read_count <= 0) {
      break;
    }
    request_data.append(buffer.data(), static_cast<std::size_t>(read_count));
    if (expected_request_bytes == 0) {
      expected_request_bytes =
        naim::controller::ControllerHttpServerSupport::ExpectedRequestBytes(request_data);
    }
    if (expected_request_bytes != 0 && request_data.size() >= expected_request_bytes) {
      break;
    }
  }

  if (!request_data.empty()) {
    try {
      const HttpRequest request =
        naim::controller::ControllerHttpServerSupport::ParseHttpRequest(request_data);
      naim::controller::ControllerNetworkManager::SendHttpResponse(
        client_fd,
        HandleRequest(request));
    } catch (const ApiError& error) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
        client_fd,
        BuildJsonResponse(
          error.status(),
          nlohmann::json{{"error", error.code()}, {"message", error.what()}}));
    } catch (const std::exception& error) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
        client_fd,
        BuildJsonResponse(
          500,
          nlohmann::json{{"error", "internal_error"}, {"message", error.what()}}));
    }
  }
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

HttpResponse ConnectorServer::HandleRequest(const HttpRequest &request)
{
  if (request.method == "GET") {
    return HandleGet(request);
  }
  if (request.method == "POST") {
    return HandlePost(request);
  }
  if (request.method == "PUT") {
    return HandlePut(request);
  }
  if (request.method == "DELETE") {
    return HandleDelete(request);
  }
  throw ApiError(405, "method_not_allowed", "method not allowed");
}

HttpResponse ConnectorServer::HandleGet(const HttpRequest &request)
{
  const auto parts = SplitPath(request.path);

  if (parts.size() == 1 && parts[0] == "ping") {
    return BuildJsonResponse(200, nlohmann::json{});
  }

  throw ApiError(404, "not_found", "route not found");
}

HttpResponse ConnectorServer::HandlePost(const HttpRequest &request)
{

  throw ApiError(404, "not_found", "route not found");
}

HttpResponse ConnectorServer::HandlePut(const HttpRequest &request)
{
  throw ApiError(404, "not_found", "route not found");
}

HttpResponse ConnectorServer::HandleDelete(const HttpRequest &request)
{
  throw ApiError(404, "not_found", "route not found");
}

std::vector<std::string> ConnectorServer::SplitPath(const std::string &path) const
{
  std::vector<std::string> parts;
  std::string current;
  for (char ch : path) {
    if (ch == '/') {
      if (!current.empty()) {
        parts.push_back(current);
        current.clear();
      }
      continue;
    }
    current.push_back(ch);
  }
  if (!current.empty()) {
    parts.push_back(current);
  }
  return parts;
}

nlohmann::json ConnectorServer::ParseJsonBody(const HttpRequest &request)
{
  if (request.body.empty()) {
    return nlohmann::json::object();
  }
  const auto payload = nlohmann::json::parse(request.body, nullptr, false);
  if (payload.is_discarded()) {
    throw ApiError(400, "invalid_json", "request body is not valid JSON");
  }
  return payload;
}

HttpResponse ConnectorServer::BuildJsonResponse(int status_code, const nlohmann::json &payload) const
{
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump();
  response.headers["Cache-Control"] = "no-store";
  return response;
}
}
}
