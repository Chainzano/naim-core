#pragma once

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
  std::optional<HttpResponse> Handle(const HttpRequest &request);
  TaskDelegation &tasks() { return tasks_; }
  void Shutdown() { tasks_.Shutdown(); }

private:
  nlohmann::json Profiles() const;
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
