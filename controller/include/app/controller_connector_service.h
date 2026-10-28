#pragma once

#include "delegation/task_delegation_http.h"

namespace naim::controller {

// The former plane migration transport is replaced by authenticated task RPC.
class ControllerConnectorService final {
public:
  ControllerConnectorService(const std::string &database,
                             const std::string &connector_host,
                             const std::string &node_name, int connector_port,
                             int connector_proxy_port);
  void run() {}
  void Shutdown() { tasks_.Shutdown(); }
  void SetLocalRequest(TaskDelegationHttp::LocalRequest request);
  std::optional<HttpResponse> HandleRequest(const HttpRequest &request);

private:
  TaskDelegationHttp tasks_;
};

} // namespace naim::controller
