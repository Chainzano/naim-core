#include "naim/api/http/controller_http_server.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <syncstream>
#include <thread>
#include <utility>

#include "naim/api/http/json_body_check.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/http/route_list.h"
#include "naim/api/interaction/managed_operations_http_service.h"
#include "naim/api/office/plane_office_stream_request.h"
#include "naim/control/interaction/interaction_dispatch_registry.h"
#include "naim/control/office/plane_office_stream.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_network_manager.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include <naim/state/state_json_runtime_codecs.h>

using nlohmann::json;

namespace naim::controller {
namespace {

constexpr std::size_t kMaxConcurrentConnections = 256;
constexpr std::size_t kMaxRequestHeaderBytes = 64 * 1024;
constexpr std::size_t kMaxRequestBytes = 64 * 1024 * 1024;
constexpr auto kRequestReadIdleTimeout = std::chrono::seconds(15);

class ActiveConnectionGuard final {
 public:
  explicit ActiveConnectionGuard(std::atomic<std::size_t>* counter)
      : counter_(counter) {}
  ~ActiveConnectionGuard() { counter_->fetch_sub(1); }

 private:
  std::atomic<std::size_t>* counter_;
};

void SendJsonErrorAndClose(
    const ControllerHttpServer::SocketHandle client_fd,
    const int status_code,
    const std::string& message) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = json{{"status", "error"}, {"message", message}}.dump();
  ControllerNetworkManager::SendHttpResponse(client_fd, response);
  ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

std::atomic<bool>* g_controller_http_server_stop_requested = nullptr;

void ControllerHttpServerSignalHandler(int) {
  if (g_controller_http_server_stop_requested != nullptr) {
    g_controller_http_server_stop_requested->store(true);
  }
}

struct SseStreamRequest {
  std::optional<std::string> plane_name;
  std::optional<std::string> node_name;
  std::optional<std::string> worker_name;
  std::optional<std::string> category;
  int limit = 100;
  std::optional<int> last_event_id;
};

struct TelemetryStreamRequest {
  std::optional<std::string> plane_name;
  std::uint64_t last_sequence = 0;
};

class TelemetryStreamScope final {
 public:
  explicit TelemetryStreamScope(std::string stream_name)
      : stream_name_(std::move(stream_name)) {
    TelemetryLiveStore::Instance().RecordStreamOpened(stream_name_);
  }

  ~TelemetryStreamScope() {
    TelemetryLiveStore::Instance().RecordStreamClosed(stream_name_);
  }

  void RecordSendFailure() const {
    TelemetryLiveStore::Instance().RecordStreamSendFailure(stream_name_);
  }

  void RecordReplayRequired() const {
    TelemetryLiveStore::Instance().RecordStreamReplayRequired(stream_name_);
  }

 private:
  std::string stream_name_;
};

std::optional<std::string> FindQueryString(
    const HttpRequest& request,
    const std::string& key) {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<int> FindQueryInt(
    const HttpRequest& request,
    const std::string& key) {
  const auto value = FindQueryString(request, key);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return std::stoi(*value);
}

SseStreamRequest ParseSseStreamRequest(const HttpRequest& request) {
  SseStreamRequest stream_request;
  stream_request.plane_name = FindQueryString(request, "plane");
  stream_request.node_name = FindQueryString(request, "node");
  stream_request.worker_name = FindQueryString(request, "worker");
  stream_request.category = FindQueryString(request, "category");
  stream_request.limit = FindQueryInt(request, "limit").value_or(100);
  stream_request.last_event_id = FindQueryInt(request, "since_id");
  if (!stream_request.last_event_id.has_value()) {
    const auto header_value =
        ControllerHttpServerSupport::FindHeaderString(request, "last-event-id");
    if (header_value.has_value()) {
      stream_request.last_event_id = std::stoi(*header_value);
    }
  }
  return stream_request;
}

TelemetryStreamRequest ParseTelemetryStreamRequest(const HttpRequest& request) {
  TelemetryStreamRequest stream_request;
  stream_request.plane_name = FindQueryString(request, "plane");
  if (const auto since = FindQueryString(request, "since_sequence"); since.has_value()) {
    stream_request.last_sequence = static_cast<std::uint64_t>(std::stoull(*since));
  } else {
    const auto header_value =
        ControllerHttpServerSupport::FindHeaderString(request, "last-event-id");
    if (header_value.has_value()) {
      stream_request.last_sequence = static_cast<std::uint64_t>(std::stoull(*header_value));
    }
  }
  return stream_request;
}

}  // namespace

ControllerHttpServer::ControllerHttpServer(Deps deps) : deps_(std::move(deps)) {}

bool ControllerHttpServer::StopsWithClient(const RoutedRequest& request) {
  static const RouteList<bool> completion{{"chat.complete", true}};
  if (completion.Find(request) != nullptr) {
    return InteractionDispatchRegistry::Instance().Find(request.Argument("id")) != nullptr ||
           request.http().headers.contains("x-naim-managed-inference");
  }
  return ManagedOperationsHttpService::IsInvocation(request);
}

void ControllerHttpServer::InstallSignalHandlers(
    std::atomic<bool>* stop_requested) {
  g_controller_http_server_stop_requested = stop_requested;
  ::signal(SIGINT, ControllerHttpServerSignalHandler);
  ::signal(SIGTERM, ControllerHttpServerSignalHandler);
#if !defined(_WIN32)
  ::signal(SIGPIPE, SIG_IGN);
#endif
}

std::string ControllerHttpServer::BuildSseEventName(
    const naim::EventRecord& event) {
  if (!event.category.empty() && !event.event_type.empty()) {
    return event.category + "." + event.event_type;
  }
  if (!event.category.empty()) {
    return event.category;
  }
  if (!event.event_type.empty()) {
    return event.event_type;
  }
  return "event";
}

void ControllerHttpServer::StreamEventsSse(
    const SocketHandle client_fd,
    const std::string& db_path,
    const HttpRequest& request,
    const BuildEventPayloadItemFn build_event_payload_item,
    std::shared_ptr<SharedState> state) {
  const SseStreamRequest stream_request = ParseSseStreamRequest(request);
  int last_event_id = stream_request.last_event_id.value_or(0);
  if (!ControllerNetworkManager::SendSseHeaders(client_fd)) {
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return;
  }
  if (!ControllerNetworkManager::SendSseCommentFrame(client_fd, " connected")) {
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return;
  }

  auto last_keepalive = std::chrono::steady_clock::now();
  while (!state->stop_requested.load()) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto events = store.LoadEvents(
        stream_request.plane_name,
        stream_request.node_name,
        stream_request.worker_name,
        stream_request.category,
        stream_request.limit,
        last_event_id > 0 ? std::optional<int>(last_event_id) : std::nullopt,
        true);
    for (const auto& event : events) {
      const std::string payload = build_event_payload_item(event).dump();
      if (!ControllerNetworkManager::SendSseEventFrame(
              client_fd,
              event.id,
              BuildSseEventName(event),
              payload)) {
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_event_id = std::max(last_event_id, event.id);
      last_keepalive = std::chrono::steady_clock::now();
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - last_keepalive >= std::chrono::seconds(5)) {
      if (!ControllerNetworkManager::SendSseCommentFrame(
              client_fd,
              " keepalive")) {
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_keepalive = now;
    }

    naim::platform::PollFd fd_state{};
    fd_state.fd = client_fd;
    fd_state.events = POLLIN | POLLERR | POLLHUP;
    const int poll_result = naim::platform::Poll(&fd_state, 1, 1000);
    if (poll_result < 0) {
      if (naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      break;
    }
    if (poll_result == 0) {
      continue;
    }
    if ((fd_state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      break;
    }
    if ((fd_state.revents & POLLIN) != 0) {
      char scratch[1];
      const ssize_t read_count = recv(client_fd, scratch, sizeof(scratch), MSG_PEEK);
      if (read_count <= 0) {
        break;
      }
    }
  }

  ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

void ControllerHttpServer::StreamTelemetrySse(
    const SocketHandle client_fd,
    const HttpRequest& request,
    std::shared_ptr<SharedState> state) {
  const TelemetryStreamScope stream_scope("telemetry");
  const TelemetryStreamRequest stream_request = ParseTelemetryStreamRequest(request);
  std::uint64_t last_sequence = stream_request.last_sequence;
  if (!ControllerNetworkManager::SendSseHeaders(client_fd)) {
    stream_scope.RecordSendFailure();
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return;
  }
  if (!ControllerNetworkManager::SendSseCommentFrame(client_fd, " telemetry connected")) {
    stream_scope.RecordSendFailure();
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return;
  }

  auto initial_delta = TelemetryLiveStore::Instance().LoadStreamDeltaAfter(
      last_sequence,
      stream_request.plane_name);
  if (last_sequence == 0 || initial_delta.replay_required) {
    if (initial_delta.replay_required) {
      stream_scope.RecordReplayRequired();
    }
    auto snapshot = TelemetryLiveStore::Instance().BuildSnapshot(
        stream_request.plane_name,
        0);
    snapshot["replay"] = nlohmann::json{
        {"required", initial_delta.replay_required},
        {"reason", initial_delta.replay_reason},
        {"requested_sequence", initial_delta.requested_sequence},
        {"first_available_sequence", initial_delta.first_available_sequence},
        {"latest_sequence", initial_delta.latest_sequence},
        {"dropped_frames_total", initial_delta.dropped_frames_total},
    };
    if (!ControllerNetworkManager::SendSseEventFrame(
            client_fd,
            static_cast<int>(TelemetryLiveStore::Instance().LatestSequence() % 2147483647ULL),
            "telemetry.snapshot",
            snapshot.dump())) {
      stream_scope.RecordSendFailure();
      ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
      return;
    }
    last_sequence = std::max(last_sequence, TelemetryLiveStore::Instance().LatestSequence());
  }

  auto last_keepalive = std::chrono::steady_clock::now();
  while (!state->stop_requested.load()) {
    auto delta =
        TelemetryLiveStore::Instance().LoadStreamDeltaAfter(last_sequence, stream_request.plane_name);
    if (delta.replay_required) {
      stream_scope.RecordReplayRequired();
      auto snapshot = TelemetryLiveStore::Instance().BuildSnapshot(
          stream_request.plane_name,
          0);
      snapshot["replay"] = nlohmann::json{
          {"required", true},
          {"reason", delta.replay_reason},
          {"requested_sequence", delta.requested_sequence},
          {"first_available_sequence", delta.first_available_sequence},
          {"latest_sequence", delta.latest_sequence},
          {"dropped_frames_total", delta.dropped_frames_total},
      };
      if (!ControllerNetworkManager::SendSseEventFrame(
              client_fd,
              static_cast<int>(delta.latest_sequence % 2147483647ULL),
              "telemetry.snapshot",
              snapshot.dump())) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_sequence = std::max(last_sequence, delta.latest_sequence);
      last_keepalive = std::chrono::steady_clock::now();
      continue;
    }
    for (const auto& frame : delta.frames) {
      const std::string payload = naim::SerializeHostTelemetryFrameJson(frame);
      if (!ControllerNetworkManager::SendSseEventFrame(
              client_fd,
              static_cast<int>(frame.sequence % 2147483647ULL),
              "telemetry.node",
              payload)) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_sequence = std::max(last_sequence, frame.sequence);
      last_keepalive = std::chrono::steady_clock::now();
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - last_keepalive >= std::chrono::seconds(5)) {
      if (!ControllerNetworkManager::SendSseCommentFrame(
              client_fd,
              " telemetry keepalive")) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_keepalive = now;
    }

    naim::platform::PollFd fd_state{};
    fd_state.fd = client_fd;
    fd_state.events = POLLIN | POLLERR | POLLHUP;
    const int poll_result = naim::platform::Poll(&fd_state, 1, 250);
    if (poll_result < 0) {
      if (naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      break;
    }
    if (poll_result == 0) {
      continue;
    }
    if ((fd_state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      break;
    }
    if ((fd_state.revents & POLLIN) != 0) {
      char scratch[1];
      const ssize_t read_count = recv(client_fd, scratch, sizeof(scratch), MSG_PEEK);
      if (read_count <= 0) {
        break;
      }
    }
  }

  ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

void ControllerHttpServer::StreamLiveSse(
    const SocketHandle client_fd,
    const std::string& db_path,
    const HttpRequest& request,
    const BuildEventPayloadItemFn build_event_payload_item,
    std::shared_ptr<SharedState> state) {
  const TelemetryStreamScope stream_scope("live");
  const SseStreamRequest event_request = ParseSseStreamRequest(request);
  const TelemetryStreamRequest telemetry_request = ParseTelemetryStreamRequest(request);
  int last_event_id = event_request.last_event_id.value_or(0);
  std::uint64_t last_sequence = telemetry_request.last_sequence;
  if (!ControllerNetworkManager::SendSseHeaders(client_fd)) {
    stream_scope.RecordSendFailure();
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return;
  }
  if (!ControllerNetworkManager::SendSseCommentFrame(client_fd, " live connected")) {
    stream_scope.RecordSendFailure();
    ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return;
  }

  auto initial_delta = TelemetryLiveStore::Instance().LoadStreamDeltaAfter(
      last_sequence,
      telemetry_request.plane_name);
  if (last_sequence == 0 || initial_delta.replay_required) {
    if (initial_delta.replay_required) {
      stream_scope.RecordReplayRequired();
    }
    auto snapshot = TelemetryLiveStore::Instance().BuildSnapshot(
        telemetry_request.plane_name,
        0);
    snapshot["topic"] = "telemetry";
    snapshot["replay"] = nlohmann::json{
        {"required", initial_delta.replay_required},
        {"reason", initial_delta.replay_reason},
        {"requested_sequence", initial_delta.requested_sequence},
        {"first_available_sequence", initial_delta.first_available_sequence},
        {"latest_sequence", initial_delta.latest_sequence},
        {"dropped_frames_total", initial_delta.dropped_frames_total},
    };
    if (!ControllerNetworkManager::SendSseEventFrame(
            client_fd,
            static_cast<int>(TelemetryLiveStore::Instance().LatestSequence() % 2147483647ULL),
            "telemetry.snapshot",
            snapshot.dump())) {
      stream_scope.RecordSendFailure();
      ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
      return;
    }
    last_sequence = std::max(last_sequence, TelemetryLiveStore::Instance().LatestSequence());
  }

  auto last_keepalive = std::chrono::steady_clock::now();
  while (!state->stop_requested.load()) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto events = store.LoadEvents(
        event_request.plane_name,
        event_request.node_name,
        event_request.worker_name,
        event_request.category,
        event_request.limit,
        last_event_id > 0 ? std::optional<int>(last_event_id) : std::nullopt,
        true);
    for (const auto& event : events) {
      auto payload = build_event_payload_item(event);
      payload["topic"] = "events";
      if (!ControllerNetworkManager::SendSseEventFrame(
              client_fd,
              event.id,
              "events." + BuildSseEventName(event),
              payload.dump())) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_event_id = std::max(last_event_id, event.id);
      last_keepalive = std::chrono::steady_clock::now();
    }

    auto delta = TelemetryLiveStore::Instance().LoadStreamDeltaAfter(
        last_sequence,
        telemetry_request.plane_name);
    if (delta.replay_required) {
      stream_scope.RecordReplayRequired();
      auto snapshot = TelemetryLiveStore::Instance().BuildSnapshot(
          telemetry_request.plane_name,
          0);
      snapshot["topic"] = "telemetry";
      snapshot["replay"] = nlohmann::json{
          {"required", true},
          {"reason", delta.replay_reason},
          {"requested_sequence", delta.requested_sequence},
          {"first_available_sequence", delta.first_available_sequence},
          {"latest_sequence", delta.latest_sequence},
          {"dropped_frames_total", delta.dropped_frames_total},
      };
      if (!ControllerNetworkManager::SendSseEventFrame(
              client_fd,
              static_cast<int>(delta.latest_sequence % 2147483647ULL),
              "telemetry.snapshot",
              snapshot.dump())) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_sequence = std::max(last_sequence, delta.latest_sequence);
      last_keepalive = std::chrono::steady_clock::now();
    }
    for (const auto& frame : delta.frames) {
      auto payload = nlohmann::json::parse(naim::SerializeHostTelemetryFrameJson(frame));
      payload["topic"] = "telemetry";
      if (!ControllerNetworkManager::SendSseEventFrame(
              client_fd,
              static_cast<int>(frame.sequence % 2147483647ULL),
              "telemetry.node",
              payload.dump())) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_sequence = std::max(last_sequence, frame.sequence);
      last_keepalive = std::chrono::steady_clock::now();
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - last_keepalive >= std::chrono::seconds(5)) {
      if (!ControllerNetworkManager::SendSseCommentFrame(client_fd, " live keepalive")) {
        stream_scope.RecordSendFailure();
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      last_keepalive = now;
    }

    naim::platform::PollFd fd_state{};
    fd_state.fd = client_fd;
    fd_state.events = POLLIN | POLLERR | POLLHUP;
    const int poll_result = naim::platform::Poll(&fd_state, 1, 250);
    if (poll_result < 0) {
      if (naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      break;
    }
    if (poll_result == 0) {
      continue;
    }
    if ((fd_state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      break;
    }
    if ((fd_state.revents & POLLIN) != 0) {
      char scratch[1];
      const ssize_t read_count = recv(client_fd, scratch, sizeof(scratch), MSG_PEEK);
      if (read_count <= 0) {
        break;
      }
    }
  }

  ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

int ControllerHttpServer::Serve(const Config& config) {
  auto state = std::make_shared<SharedState>();
  state->stop_requested.store(false);
  InstallSignalHandlers(&state->stop_requested);
  struct SignalScope {
    std::shared_ptr<SharedState> state;
    ~SignalScope() {
      state->stop_requested.store(true);
      g_controller_http_server_stop_requested = nullptr;
    }
  } signal_scope{state};

  naim::ControllerStore store(config.db_path);
  store.Initialize();
  if (config.restore_telemetry) {
    TelemetryLiveStore::Instance().ConfigureFromEnvironment(config.db_path);
  }

  struct ListenSockets {
    std::vector<SocketHandle> handles;
    ~ListenSockets() {
      for (const auto fd : handles)
        ControllerNetworkManager::CloseSocket(fd);
    }
  } sockets;
  std::vector<std::string> hosts{config.listen_host};
  hosts.insert(hosts.end(), config.additional_listen_hosts.begin(),
               config.additional_listen_hosts.end());
  std::vector<naim::platform::PollFd> listeners;
  for (const auto &host : hosts) {
    const auto fd =
        ControllerNetworkManager::CreateListenSocket(host, config.listen_port);
    sockets.handles.push_back(fd);
    naim::platform::PollFd item{};
    item.fd = fd;
    item.events = POLLIN;
    listeners.push_back(item);
  }
  std::cout << "naim-controller serve\n";
  for (const auto &host : hosts) {
    std::cout << "listen=" << host << ":" << config.listen_port << "\n";
  }
  std::cout << "db=" << config.db_path << "\n";
  std::cout << "artifacts_root=" << config.artifacts_root << "\n";
  std::cout.flush();
  if (config.on_ready) config.on_ready();

  while (!state->stop_requested.load()) {

    if (deps_.pull_connector_socket) {
      deps_.pull_connector_socket();
    }

    const int poll_result =
        naim::platform::Poll(listeners.data(), listeners.size(), 250);
    if (poll_result < 0) {
      if (state->stop_requested.load() ||
          naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }

      throw std::runtime_error("poll failed: " +
                               ControllerNetworkManager::SocketErrorMessage());
    }
    const auto ready =
        std::find_if(listeners.begin(), listeners.end(), [](const auto &item) {
          return (item.revents & POLLIN) != 0;
        });
    if (ready == listeners.end())
      continue;
    const SocketHandle listen_fd = ready->fd;
    const std::string listener_host =
        hosts[std::distance(listeners.begin(), ready)];

    sockaddr_in client_address{};
    socklen_t client_address_size = sizeof(client_address);
    const SocketHandle client_fd = accept(
        listen_fd,
        reinterpret_cast<sockaddr*>(&client_address),
        &client_address_size);
    if (!naim::platform::IsSocketValid(client_fd)) {
      if (state->stop_requested.load() ||
          naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      const std::string error = ControllerNetworkManager::SocketErrorMessage();
      throw std::runtime_error("accept failed: " + error);
    }
    if (state->active_connections.fetch_add(1) >= kMaxConcurrentConnections) {
      state->active_connections.fetch_sub(1);
      SendJsonErrorAndClose(client_fd, 503, "too many concurrent connections");
      continue;
    }

    std::array<char, INET_ADDRSTRLEN> remote_address_buffer{};
    const char* remote_address_text = inet_ntop(
        AF_INET,
        &client_address.sin_addr,
        remote_address_buffer.data(),
        remote_address_buffer.size());
    const std::string remote_address =
        remote_address_text == nullptr ? std::string{} : remote_address_text;
    const auto deps = deps_;
    const std::string db_path = config.db_path;
    std::thread([client_fd, db_path, deps, state, remote_address,
                 listener_host]() {
      ActiveConnectionGuard connection_guard(&state->active_connections);
      std::string request_data;
      std::array<char, 8192> buffer{};
      std::size_t expected_request_bytes = 0;
      auto last_progress = std::chrono::steady_clock::now();
      while (true) {
        naim::platform::PollFd client_state{};
        client_state.fd = client_fd;
        client_state.events = POLLIN | POLLERR | POLLHUP;
        const int poll_result = naim::platform::Poll(&client_state, 1, 1000);
        if (poll_result < 0) {
          if (naim::platform::LastSocketErrorWasInterrupted()) {
            continue;
          }
          ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
          return;
        }
        if (poll_result == 0) {
          if (std::chrono::steady_clock::now() - last_progress >=
              kRequestReadIdleTimeout) {
            SendJsonErrorAndClose(client_fd, 408, "request read timed out");
            return;
          }
          continue;
        }
        if ((client_state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
            (client_state.revents & POLLIN) == 0) {
          ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
          return;
        }
        const ssize_t read_count = recv(client_fd, buffer.data(), buffer.size(), 0);
        if (read_count <= 0) {
          break;
        }
        last_progress = std::chrono::steady_clock::now();
        request_data.append(buffer.data(), static_cast<std::size_t>(read_count));
        if (expected_request_bytes == 0) {
          if (request_data.find("\r\n\r\n") == std::string::npos &&
              request_data.size() > kMaxRequestHeaderBytes) {
            SendJsonErrorAndClose(client_fd, 431, "request headers are too large");
            return;
          }
          try {
            expected_request_bytes =
                ControllerHttpServerSupport::ExpectedRequestBytes(request_data);
          } catch (const std::exception& error) {
            SendJsonErrorAndClose(client_fd, 400, error.what());
            return;
          }
          if (expected_request_bytes > kMaxRequestBytes) {
            SendJsonErrorAndClose(client_fd, 413, "request body is too large");
            return;
          }
        }
        if (expected_request_bytes != 0 &&
            request_data.size() >= expected_request_bytes) {
          request_data.resize(expected_request_bytes);
          break;
        }
      }

      if (request_data.empty() || expected_request_bytes == 0 ||
          request_data.size() < expected_request_bytes) {
        SendJsonErrorAndClose(client_fd, 400, "incomplete HTTP request");
        return;
      }

      HttpRequest request = ControllerHttpServerSupport::ParseHttpRequest(request_data);
      request.remote_address = remote_address;
      request.listener_host = listener_host;
      static const RouteActions<Stream> streams{
          {"system.telemetry.stream", Stream::kTelemetry},
          {"events.stream", Stream::kEvents},
          {"system.live.stream", Stream::kLive}};
      // The chat handler refuses the path when this server does not stream.
      static const RouteList<bool> chat_stream{{"chat.stream", true}};
      const RoutedRequest routed(request);
      if (const auto refused = JsonBodyCheck::Refuse(routed)) {
        ControllerNetworkManager::SendHttpResponse(client_fd, *refused);
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
        return;
      }
      const auto* stream = streams.Find(routed);
      const auto opens = [stream](Stream kind) { return stream != nullptr && *stream == kind; };
      if (opens(Stream::kTelemetry) || opens(Stream::kEvents) || opens(Stream::kLive)) {
        if (!deps.authorize_stream) {
          SendJsonErrorAndClose(client_fd, 404, "not found");
          return;
        }
        if (const auto refused = deps.authorize_stream(request)) {
          ControllerNetworkManager::SendHttpResponse(client_fd, *refused);
          ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
          return;
        }
      }
      if (opens(Stream::kTelemetry)) {
        StreamTelemetrySse(client_fd, request, state);
        return;
      }
      if (opens(Stream::kEvents)) {
        StreamEventsSse(
            client_fd, db_path, request, deps.build_event_payload_item, state);
        return;
      }
      if (opens(Stream::kLive)) {
        StreamLiveSse(
            client_fd, db_path, request, deps.build_event_payload_item, state);
        return;
      }
      if (deps.stream_plane_office_sse &&
          PlaneOfficeStreamRequest::PlaneName(routed).has_value()) {
        deps.stream_plane_office_sse(client_fd, db_path, request);
        return;
      }
      if (deps.stream_plane_interaction_sse && chat_stream.Find(routed) != nullptr) {
        deps.stream_plane_interaction_sse(client_fd, db_path, request);
        return;
      }
      try {
        std::optional<ScopedInteractionClientCancellation> cancellation;
        if (StopsWithClient(routed))
          cancellation.emplace(client_fd);
        const HttpResponse response = deps.handle_request(request);
        if (response.status_code >= 500)
          std::osyncstream(std::clog)
              << "controller_http_failure method=" << request.method
              << " path=" << request.path << " status=" << response.status_code
              << '\n';
        ControllerNetworkManager::SendHttpResponse(client_fd, response);
      } catch (const std::exception &) {
        SendJsonErrorAndClose(client_fd, 500, "internal server error");
        return;
      }
      ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    }).detach();
  }

  return 0;
}

}  // namespace naim::controller
