#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/delegation/executor_profiles.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/control/delegation/task_executor.h"
#include "naim/control/infra/service_result.h"

namespace naim::controller {

// The tasks that users of this Controller start, here or on an approved peer.
// `owner` is the authenticated user, with the MCP key when the request has one.
class DelegatedTasks final {
 public:
  DelegatedTasks(const std::string& database, const LocalController& controller,
                 const TelemetryLiveStore& telemetry);

  // The tasks of one owner, with a label for the Controller that runs each.
  nlohmann::json List(const std::string& owner);
  ServiceResult Submit(const std::string& owner, int user_id, const nlohmann::json& request);
  nlohmann::json ApprovePeer(nlohmann::json approval);
  const ExecutorProfiles& profiles() const { return profiles_; }
  TaskDelegation& tasks() { return tasks_; }

 private:
  static std::string PeerLabel(const std::string& endpoint);

  ExecutorProfiles profiles_;
  TaskExecutor executor_;
  // Last, because its workers use the members above.
  TaskDelegation tasks_;
};

}  // namespace naim::controller
