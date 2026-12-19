#pragma once

#include <cstdint>
#include <string>

#include "naim/control/delegation/task_delegation.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The HTTP connection to the runtime of a task. It sends no credentials,
// follows no redirects and uses no proxy of the environment.
class TaskRuntimeTransport final {
 public:
  struct Request {
    std::string url;
    std::string body;
    std::string content_type;
    std::int64_t timeout_ms = 0;
    // `emit` gets the bytes of the answer, and the body of the answer is empty.
    bool stream = false;
  };

  // Both throw TaskDelegationError when there is no complete answer.
  static HttpResponse Post(const Request& request, const TaskDelegation::Emit& emit,
                           const TaskDelegation::Cancelled& cancelled);
  static bool IsReady(const std::string& endpoint);

 private:
  static HttpResponse Send(const std::string& method, const Request& request,
                           const TaskDelegation::Emit& emit,
                           const TaskDelegation::Cancelled& cancelled);
};

}  // namespace naim::controller
