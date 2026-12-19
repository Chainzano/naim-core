#pragma once

#include "naim/api/delegation/controller_api_client.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/delegation/delegated_tasks.h"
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
