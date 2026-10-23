#pragma once

#include <functional>

#include "controller_connector_session.h"
#include "http/controller_http_transport.h"
#include "http/controller_http_types.h"
#include "interaction/interaction_types.h"
#include "naim/core/platform_compat.h"
#include "naim/runtime/connector_session.h"
#include "naim/state/sqlite_store.h"
#include <atomic>
#include <deque>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace naim::controller {

/**
 * @brief The ControllerConnectorService class this service class has connection with connector
 * and can calculate best node to redirect requests.
 */
class ControllerConnectorService {
public:
  using InteractionProxyExecutorFn = std::function<HttpResponse(const HttpRequest&)>;
  using InteractionStreamChunkFn =
      std::function<bool(const std::string& event_name, const nlohmann::json& payload)>;
  using InteractionStreamDoneFn = std::function<bool()>;
  enum Status {
    NotAvailable,
    Available,
    Ready,
  };

  struct DelegatedPlanStageResult {
    std::string plane_name;
    std::string sender_node;
    int desired_generation = 0;
    bool changed = false;
    bool created = false;
    nlohmann::json model_download;
  };


  // Quiet delegated lifecycle entry points used by the communication
  // interceptors: run the pair flow and return a UI-shaped HTTP result
  // (same {status, action, ...} contract as PlaneHttpService responses).
  struct DelegatedLifecycleResult {
    int http_code = 200;
    nlohmann::json payload = nlohmann::json::object();
  };

  ControllerConnectorService(const std::string &db_path,
                             const std::string& connectro_host,
                             const std::string& node_name,
                             int connector_port,
                             int connector_proxy_port);

  virtual ~ControllerConnectorService();


  virtual Status status() const;
  void setStatus(Status newStatus);

  /**
   * @brief run client socket with sending metrics.
   */
  void run();
  void pull();


  DelegatedLifecycleResult StartDelegatedPlanStart(const std::string& plane_name);
  virtual DelegatedLifecycleResult CreateDelegatedPlan(const std::string& plane_name);
  DelegatedLifecycleResult StopDelegatedPlane(const std::string& plane_name);
  DelegatedLifecycleResult DeleteDelegatedPlane(const std::string& plane_name);

  const std::string& db_path() const { return db_path_; }
  const std::string& node_name() const { return node_name_; }
  // Exposes the service's io_context so external pump loops can hold a
  // shared_ptr to it (keeps it alive while the pump outlives the service).
  const std::shared_ptr<boost::asio::io_context>& ioContext() const {
    return _currentContext;
  }

  void DelegatedPlanesList(); // to do ??

  nlohmann::json BuildDelegatedDownloadStatus(const std::string &sender_filter = "") const;
  nlohmann::json BuildProxyPlanStatus(const std::string &plane_name,
                                      const std::string &sender_node) const;
  // Last proxy statuses received from the helping pair (customer side).
  nlohmann::json GetProxyPlanStatus(const std::string &plane_name) const;
  // Blocks until phase is running/failed or timeout expires.
  nlohmann::json WaitProxyPlanStatus(
      const std::string &plane_name,
      std::chrono::milliseconds timeout = std::chrono::seconds(120)) const;
  // Blocks until the pair reports a staged ack (has a "staged" field) or a
  // terminal phase, or timeout expires. Used by the create-only path, which
  // must not wait for the model download / running phase to complete.
  nlohmann::json WaitProxyPlanStatusStaged(
      const std::string &plane_name,
      std::chrono::milliseconds timeout = std::chrono::seconds(30)) const;

  // Send-side interaction proxy: true when the plan was delegated away
  // (redirect criterion: this node holds delegated_on).
  bool IsDelegatedPlane(const std::string &plane_name) const;
  // Receive-side criterion: true when the plan was staged from a pair node
  // (this node holds delegated_from and executes locally).
  bool IsStagedForeignPlane(const std::string &plane_name) const;
  // Wraps the whole HTTP interaction into one JSON package and sends it
  // to the pair node (same transport as start_plan_meta). Receive-side
  // (HandleMessage branch) is intentionally out of scope here.
  HttpResponse ProxyInteractionJson(const std::string &plane_name,
                                    const std::string &method,
                                    const std::string &path,
                                    const std::string &body,
                                    const std::map<std::string, std::string> &headers,
                                    const std::map<std::string, std::string> &query_params) const;

  // Executor that runs a proxied HTTP request through the local router
  // (wired once in ServeControllerHttp; connector only knows the signature).
  void SetInteractionProxyExecutor(InteractionProxyExecutorFn executor);
  HttpResponse ExecuteProxiedInteraction(const HttpRequest& request);
  // Local plane creation executor: runs POST /api/v1/planes body through the
  // local upsert path (wired once in ServeControllerHttp). Used by the
  // create-plane interceptor so the local row exists before CreateDelegatedPlan.
  using LocalPlaneCreateFn = std::function<HttpResponse(
      const std::string& db_path, const std::string& artifacts_root,
      const HttpRequest& request)>;
  void SetLocalPlaneCreateExecutor(LocalPlaneCreateFn executor);
  virtual HttpResponse ExecuteLocalPlaneCreate(const std::string& db_path,
                                       const std::string& artifacts_root,
                                       const HttpRequest& request);
  // Executor variant for SSE streams: same preparation/generation path,
  // but frames go to on_chunk/on_done instead of a socket (receive side).
  void SetInteractionStreamExecutor(
      std::function<bool(const HttpRequest&, const std::string&, InteractionStreamChunkFn,
                         InteractionStreamDoneFn, std::shared_ptr<std::atomic<bool>>)>
          executor);
  bool ExecuteProxiedInteractionStream(const HttpRequest& request, const std::string& request_id,
                                       InteractionStreamChunkFn on_chunk,
                                       InteractionStreamDoneFn on_done,
                                       std::shared_ptr<std::atomic<bool>> cancelled);
  // Chunk queue for one delegated SSE stream (customer side).
  void RememberProxyStreamChunk(const std::string& request_id, const std::string& event_name,
                                const nlohmann::json& payload);
  void RememberProxyStreamEnd(const std::string& request_id, const std::string& end_state,
                              const std::string& error = "");
  // Blocks until the next chunk/end arrives or timeout expires.
  // Returns true when a frame was consumed (event_name/payload or end).
  bool WaitProxyStreamFrame(const std::string& request_id, std::string& event_name,
                            nlohmann::json& payload, bool& stream_ended,
                            std::string& end_state, std::string& error,
                            std::chrono::milliseconds timeout) const;
  void CancelProxyStream(const std::string& request_id);
  // Fire-and-forget start of a delegated SSE stream (customer side).
  // Returns the request_id used for chunk correlation.
  std::string SendProxyStreamStart(const std::string& plane_name, const std::string& method,
                                   const std::string& path, const std::string& body,
                                   const std::map<std::string, std::string>& headers,
                                   const std::map<std::string, std::string>& query_params);
  // Relays one delegated SSE stream into an already-opened client socket
  // with identical framing (honest per-chunk redirect, no UI change).
  // Returns true when the stream reached a terminal state (done/error).
  bool ProxyStreamToSocket(naim::platform::SocketHandle client_fd, const std::string& plane_name,
                           const HttpRequest& request);

  virtual bool isOverload() const;

  // For tests / manual staging without an open pair session.
  DelegatedPlanStageResult StageDelegatedPlanMeta(
      const std::string &plane_name,
      const std::string &sender_node,
      const nlohmann::json &bundle_json);

  // void proxy(const HttpRequest & request); // to do

 protected:
  void StartPlanImpl(const std::string& plane_name);
  virtual void CreatePlanImpl(const std::string& plane_name);
  void StopPlanImpl(const std::string& plane_name);
  void DeleteDelegatedPlanImpl(const std::string& plane_name);
  // Shared first-delegation step: sends start_plan_meta once and marks the
  // local row as delegated. Re-send happens only after local reconfiguration
  // (delegated_on reset). Used by both StartPlanImpl and CreatePlanImpl.
  virtual void SendPlanMetaOnce(const std::string& plane_name, ControllerStore& store);

  virtual nlohmann::json resolvePlanMetaData(const std::string &plane_name,
                                     ControllerStore &store);
  virtual void resolvePing();

 private:
  void HandleMessage(const nlohmann::json& payload, std::weak_ptr<Session> sender);
  void HandleError(const boost::system::error_code &ec, std::weak_ptr<Session> sender);
  void SendNodeStatusLoop();
  // Re-establish the proxy WS session after a connect/handshake/read/write
  // failure. Rate-limited to once per second so a persistently down proxy does
  // not cause a tight connect/reject loop.
  void Reconnect();

  void SavePlanMetaData(const std::string &plane_name,
                        const std::string &sender_node,
                        const nlohmann::json &payload);
  void SavePlanMetaData(const nlohmann::json &payload);

  void SendPlanStatus(const std::string &plane_name,
                      const std::string &sender_node,
                      const nlohmann::json &status);
  void SendDelegatedStatusLoop();

 protected:
  // Test seam: lets in-process stubs record the receive-side proxy status.
  void RememberProxyPlanStatus(const std::string &plane_name,
                               const nlohmann::json &status);

  private:
  // Thread-safe session accessor: Reconnect() (io thread and the status
  // loop thread) replaces the session concurrently with readers on the
  // HTTP threads, so the shared_ptr must always be copied atomically.
  // After run() it is never stored as null again.
  std::shared_ptr<ProxyAsyncSession> CurrentSession() const {
    return _currentSession.load();
  }

  void RememberProxyInteractionResponse(const std::string &request_id,
                                        const nlohmann::json &response);
  void SendProxyInteractionResponse(const std::string& plane_name,
                                    const std::string& request_id,
                                    const nlohmann::json& answer);

  std::thread refreshing_thread_;
  std::shared_ptr<boost::asio::io_context> _currentContext;
  // Atomic: Reconnect() (io thread via HandleError AND the status loop thread)
  // replaces the session concurrently with readers on the HTTP threads and
  // the status loop. A plain shared_ptr written from one thread while another
  // copies it is a data race on the control block (observed: heap corruption).
  std::atomic<std::shared_ptr<ProxyAsyncSession>> _currentSession;

  mutable std::mutex proxy_status_mutex_;
  mutable std::condition_variable proxy_status_cv_;
  mutable std::map<std::string, nlohmann::json> last_proxy_status_;
  mutable std::mutex proxy_interaction_mutex_;
  mutable std::condition_variable proxy_interaction_cv_;
  mutable std::map<std::string, nlohmann::json> proxy_interaction_responses_;
  mutable std::uint64_t proxy_interaction_counter_ = 0;
  mutable std::atomic<bool> delegated_status_loop_started_{false};
  // Proxied interaction execution (receive side): runs through the local
  // HTTP router. Only a signature is known here; wired once at serve time.
  InteractionProxyExecutorFn interaction_proxy_executor_;
  LocalPlaneCreateFn local_plane_create_executor_;
  std::function<bool(const HttpRequest&, const std::string&, InteractionStreamChunkFn,
                     InteractionStreamDoneFn, std::shared_ptr<std::atomic<bool>>)>
      interaction_stream_executor_;
  // Streamed SSE frames from the pair node (customer side), per request_id.
  struct ProxyStreamFrame {
    bool ended = false;
    std::string event_name;
    nlohmann::json payload = nlohmann::json::object();
    std::string end_state;
    std::string error;
  };
  mutable std::mutex proxy_stream_mutex_;
  mutable std::condition_variable proxy_stream_cv_;
  mutable std::map<std::string, std::deque<ProxyStreamFrame>> proxy_stream_frames_;
  mutable std::map<std::string, bool> proxy_stream_cancelled_;

  mutable bool overloaded_ = false;

  std::string host_;
  std::string node_name_;
  std::string db_path_;
  int port_;
  int proxy_port_;
  int ping_ = 0;
  std::atomic<Status> status_{NotAvailable};
  std::atomic<bool> running_{false};

  // Reconnection state. connected_ is optimistically true: run() starts the
  // initial session, and the loop heartbeats until the proxy answers. Any
  // session error (failed connect/handshake or read) clears it via
  // HandleError. It is set again on the first message from the (re)connected
  // session — until then a Ready node keeps heartbeating so the (re)started
  // proxy re-registers it. session_dead_ marks that the CURRENT session has
  // errored and must be replaced; the status loop's fallback re-arms the
  // reconnect while it stays true (the event path's retry can be swallowed
  // by the rate limiter, so the polling loop is the guarantee).
  std::atomic<bool> connected_{true};
  std::atomic<bool> session_dead_{false};
  tcp::resolver::results_type proxy_endpoints_;
  std::mutex reconnect_mutex_;
  std::chrono::steady_clock::time_point last_reconnect_{};

};
}  // namespace naim::controller
