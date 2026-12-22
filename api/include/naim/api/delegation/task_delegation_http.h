#pragma once

#include "naim/api/delegation/controller_api_client.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/delegation/delegated_tasks.h"
#include "naim/planning/node_freshness.h"
#include "naim/planning/node_selection_config.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/http/public_address.h"
#include <optional>
#include <string>

namespace naim::controller {

// Lives for the lifetime of the Controller HTTP server. Runtime profiles and
// approvals are administrator-owned; no peer can supply an executor address.
class TaskDelegationHttp final {
public:
  using LocalRequest = ControllerApiClient::Handler;
  TaskDelegationHttp(std::string database, const SignInSettings &sign_in,
                     const TelemetryLiveStore &telemetry);
  void SetLocalRequest(LocalRequest request);
  // The overload threshold the capabilities derive available_slots from: the
  // single policy source (NodeSelectionPolicyConfig), set at wiring time.
  void SetOverloadThreshold(double threshold) {
    delegated_.SetOverloadThreshold(threshold);
  }
  // The plane-derived local executors: the catalog of this controller's own
  // planes merges into the advertised capabilities behind the manual profile
  // registry (a manual profile with the same runtime id wins). Unset and
  // disabled (the default) -> the manual registry stays the only executor
  // source. Policy + kill switch are set at wiring time.
  void SetPlaneExecutorPolicy(naim::PlaneExecutorPolicyConfig policy) {
    delegated_.SetPlaneExecutorPolicy(std::move(policy));
  }
  void SetPlaneExecutorsEnabled(bool enabled) {
    delegated_.SetPlaneExecutorsEnabled(enabled);
  }
  // The registry the ACCEPTED peer load reports are recorded into (task 08).
  // Shared with the L2 snapshot source so discovered peers carry their
  // validated self-reported load instead of stale placeholders.
  naim::NodeLoadRegistry &peer_loads() { return delegated_.peer_loads(); }
  // The node name the controller's own load report carries (the gossip
  // identity); set at wiring time.
  void SetSelfReportNodeName(std::string name) {
    delegated_.SetSelfReportNodeName(std::move(name));
  }
  // The underlying task-delegation service (identity, approvals, the leader
  // pairing resolver): the controller wiring needs it for the leader-driven
  // dynamic delegation.
  TaskDelegation &tasks() { return delegated_.tasks(); }
  std::optional<HttpResponse> Handle(const RoutedRequest &routed);
  void Shutdown() { delegated_.tasks().Shutdown(); }

private:
  // The user who sends a request, and the owner name of the tasks.
  struct Caller {
    int user_id;
    std::string owner;
  };
  using Action = HttpResponse (TaskDelegationHttp::*)(const RoutedRequest &routed,
                                                      const Caller &caller);

  HttpResponse ListTasks(const RoutedRequest &routed, const Caller &caller);
  HttpResponse CreateTask(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ReadTask(const RoutedRequest &routed, const Caller &caller);
  HttpResponse CancelTask(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ListInterrupted(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ConfirmStopped(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ReadIdentity(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ListPeers(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ApprovePeer(const RoutedRequest &routed, const Caller &caller);
  HttpResponse RevokePeer(const RoutedRequest &routed, const Caller &caller);
  HttpResponse ListExecutors(const RoutedRequest &routed, const Caller &caller);
  HttpResponse SetExecutors(const RoutedRequest &routed, const Caller &caller);

  std::string database_;
  PublicAddress address_;
  ControllerApiClient controller_;
  DelegatedTasks delegated_;
};

} // namespace naim::controller
