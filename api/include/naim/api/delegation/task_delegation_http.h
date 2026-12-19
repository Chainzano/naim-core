#pragma once

#include "naim/api/http/routed_request.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include <functional>
#include <optional>

namespace naim::controller {

// Lives for the lifetime of the Controller HTTP server. Runtime profiles and
// approvals are administrator-owned; no peer can supply an executor address.
class TaskDelegationHttp final {
public:
  using LocalRequest = std::function<HttpResponse(const HttpRequest &)>;
  explicit TaskDelegationHttp(std::string database);
  void SetLocalRequest(LocalRequest request);
  std::optional<HttpResponse> Handle(const RoutedRequest &routed);
  TaskDelegation &tasks() { return tasks_; }
  void Shutdown() { tasks_.Shutdown(); }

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

  // The stored profiles that are valid. A profile that is not valid is logged
  // and left out, so it does not stop the other executors. `left_out` gets the
  // index and the error of each.
  nlohmann::json Profiles(nlohmann::json *left_out = nullptr) const;
  nlohmann::json Capabilities(const std::string &operation) const;
  nlohmann::json Profile(const nlohmann::json &capability) const;
  void Prepare(const nlohmann::json &task, const nlohmann::json &capability,
               const TaskDelegation::Cancelled &cancelled);
  nlohmann::json Execute(const nlohmann::json &task,
                         const nlohmann::json &capability,
                         const TaskDelegation::Emit &emit,
                         const TaskDelegation::Cancelled &cancelled);
  nlohmann::json RunTraining(const nlohmann::json &task,
                             const nlohmann::json &profile,
                             const nlohmann::json &body,
                             const TaskDelegation::Emit &emit,
                             const TaskDelegation::Cancelled &cancelled);
  nlohmann::json Local(const nlohmann::json &profile, const std::string &method,
                       const std::string &path, const nlohmann::json &body);
  static nlohmann::json CheckedProfile(const nlohmann::json &profile);

  std::string database_;
  LocalRequest local_request_;
  TaskDelegation tasks_;
};

} // namespace naim::controller
