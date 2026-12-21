#pragma once

#include "naim/api/delegation/task_delegation_http.h"

namespace naim::controller {

// The former plane migration transport is replaced by authenticated task RPC.
class ControllerConnectorService final {
public:
  ControllerConnectorService(std::string database, const SignInSettings &sign_in,
                             const TelemetryLiveStore &telemetry);
  void Shutdown() { tasks_.Shutdown(); }
  void SetLocalRequest(TaskDelegationHttp::LocalRequest request);
  std::optional<HttpResponse> HandleRequest(const RoutedRequest &request);
  // The underlying task-delegation service (identity, approvals, the leader
  // pairing resolver): the controller wiring needs it to register the
  // leader-driven dynamic delegation routes.
  TaskDelegationHttp &delegation() { return tasks_; }

private:
  TaskDelegationHttp tasks_;
};

} // namespace naim::controller
