#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <vector>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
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

    std::optional<std::filesystem::path> ui_root;
    std::string routes_summary;
    bool restore_telemetry = false;
    std::vector<std::string> additional_listen_hosts{};
    std::function<void()> on_ready{};
  };

  explicit ControllerHttpServer(Deps deps);

  int Serve(const Config& config);

  // true: the model work of the request stops when the client disconnects.
  static bool StopsWithClient(const RoutedRequest& request);

 private:
  enum class Stream { kTelemetry, kEvents, kLive, kInteraction };

  struct SharedState {
    std::atomic<bool> stop_requested{false};
    std::atomic<std::size_t> active_connections{0};
  };

  static void InstallSignalHandlers(std::atomic<bool>* stop_requested);
  static std::string BuildSseEventName(const naim::EventRecord& event);
  static void StreamEventsSse(
      SocketHandle client_fd,
      const std::string& db_path,
      const HttpRequest& request,
      BuildEventPayloadItemFn build_event_payload_item,
      std::shared_ptr<SharedState> state);
  static void StreamTelemetrySse(
      SocketHandle client_fd,
      const HttpRequest& request,
      std::shared_ptr<SharedState> state);
  static void StreamLiveSse(
      SocketHandle client_fd,
      const std::string& db_path,
      const HttpRequest& request,
      BuildEventPayloadItemFn build_event_payload_item,
      std::shared_ptr<SharedState> state);

  Deps deps_;
};

}  // namespace naim::controller
