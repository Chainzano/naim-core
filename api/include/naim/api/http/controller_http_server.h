#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

#include <vector>

#include <nlohmann/json.hpp>

#include "naim/api/http/client_connections.h"
#include "naim/api/http/operator_stream_request.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/core/platform_compat.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class ControllerHttpServer {
 public:
  using SocketHandle = naim::platform::SocketHandle;
  using RequestHandlerFn = std::function<HttpResponse(const HttpRequest&)>;
  using StreamInteractionSseFn = std::function<void(
      SocketHandle,
      const std::string&,
      const HttpRequest&)>;
  using BuildEventPayloadItemFn = std::function<nlohmann::json(
      const naim::EventRecord&)>;

  using GetBestNodeTargetFn = std::function<naim::controller::ControllerEndpointTarget()>;
  using PullConnectorSocket = std::function<void()>;
  // Returns an error response that refuses an operator event stream.
  using AuthorizeStreamFn =
      std::function<std::optional<HttpResponse>(const HttpRequest&)>;

  struct Deps {
    RequestHandlerFn handle_request;
    StreamInteractionSseFn stream_plane_interaction_sse;
    BuildEventPayloadItemFn build_event_payload_item;
    PullConnectorSocket pull_connector_socket;
    AuthorizeStreamFn authorize_stream;
    // Serves an office event stream (GET /api/v1/planes/<plane>/office/stream)
    // and closes the socket. Empty: the server has no office streams.
    StreamInteractionSseFn stream_plane_office_sse{};
  };

  struct Config {
    std::string db_path;
    std::string artifacts_root;
    std::string listen_host;
    int listen_port = 0;

    std::vector<std::string> additional_listen_hosts{};
    std::function<void()> on_ready{};
  };

  ControllerHttpServer(Deps deps, TelemetryLiveStore& telemetry);

  // Blocks until `stop` asks for a stop. Then it closes the connections without a
  // request, gives the open requests 3 seconds and closes their connections too.
  // It returns when no request uses the services in Deps. This can take longer if
  // a request waits for another computer. The event streams end at the stop, and a
  // chat stream ends when its connection closes.
  int Serve(const Config& config, std::stop_token stop);

  // true: the model work of the request stops when the client disconnects.
  static bool StopsWithClient(const RoutedRequest& request);

 private:
  static constexpr std::size_t kMaxConcurrentConnections = 256;
  static constexpr std::size_t kMaxPendingPerPeer = 32;

  enum class Stream { kTelemetry, kEvents, kLive, kInteraction };

  struct SharedState {
    std::atomic<bool> stop_requested{false};
    ClientConnections connections{kMaxConcurrentConnections, kMaxPendingPerPeer};
  };

  static std::string BuildSseEventName(const naim::EventRecord& event);
  static void StreamEventsSse(
      SocketHandle client_fd,
      const std::string& db_path,
      const OperatorStreamRequest::Events& stream_request,
      BuildEventPayloadItemFn build_event_payload_item,
      std::shared_ptr<SharedState> state);
  static void StreamTelemetrySse(
      SocketHandle client_fd,
      TelemetryLiveStore& telemetry,
      const OperatorStreamRequest::Telemetry& stream_request,
      std::shared_ptr<SharedState> state);
  static void StreamLiveSse(
      SocketHandle client_fd,
      TelemetryLiveStore& telemetry,
      const std::string& db_path,
      const OperatorStreamRequest::Events& event_request,
      const OperatorStreamRequest::Telemetry& telemetry_request,
      BuildEventPayloadItemFn build_event_payload_item,
      std::shared_ptr<SharedState> state);

  Deps deps_;
  TelemetryLiveStore& telemetry_;
};

}  // namespace naim::controller
