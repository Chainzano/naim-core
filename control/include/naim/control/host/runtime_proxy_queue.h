#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/control/host/runtime_proxy_request.h"
#include "naim/control/infra/runtime_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Sends requests to runtimes that only their node can reach. The request goes
// into the assignment queue of the node, and the answer comes back in the
// progress of the assignment.
class RuntimeProxyQueue final {
 public:
  explicit RuntimeProxyQueue(std::string db_path);

  // Waits for the answer until the end of the timeout. A failure is a local
  // result with a code such as "skills_runtime_proxy_timeout".
  RuntimeResult Send(const RuntimeProxyRequest& request) const;
  // The same with the open store of the caller.
  static RuntimeResult Send(naim::ControllerStore& store, const RuntimeProxyRequest& request);

  // Puts the request into the queue and gives the ID of its assignment. With
  // `stream` the node sends the answer in parts. Empty when the queue does not
  // have the request.
  static std::optional<int> Enqueue(naim::ControllerStore& store,
                                    const RuntimeProxyRequest& request, bool stream);
  // A node sends requests only to its own loopback address.
  static bool IsNodeLocal(const std::string& host);

 private:
  // The reason why no node can send the request.
  static std::optional<RuntimeResult> Refusal(const RuntimeProxyRequest& request);
  static RuntimeResult MissingRoute(const RuntimeProxyRequest& request);
  static RuntimeResult Wait(naim::ControllerStore& store, const RuntimeProxyRequest& request,
                            int assignment_id);
  static RuntimeResult ReadAnswer(const RuntimeProxyRequest& request,
                                  const std::string& progress_json);
  // `reason` is the end of the error code.
  static RuntimeResult Failure(const RuntimeProxyRequest& request, ServiceOutcome outcome,
                               const std::string& reason, const std::string& message);

  std::string db_path_;
};

}  // namespace naim::controller
