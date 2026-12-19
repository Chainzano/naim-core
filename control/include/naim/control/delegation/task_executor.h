#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/delegation/executor_profiles.h"
#include "naim/control/delegation/local_executor.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/control/telemetry/telemetry_live_store.h"

namespace naim::controller {

// Runs the tasks that this Controller accepts. The executor profiles say which
// runtime or Training workflow does an operation.
class TaskExecutor final {
 public:
  TaskExecutor(const std::string& database, const ExecutorProfiles& profiles,
               const LocalController& controller, const TelemetryLiveStore& telemetry);

  // What this Controller can do now. An empty operation means all operations.
  nlohmann::json Capabilities(const std::string& operation) const;
  // Starts the runtime of a capability and waits until it is ready.
  void Prepare(const nlohmann::json& capability,
               const TaskDelegation::Cancelled& cancelled) const;
  nlohmann::json Execute(const nlohmann::json& task, const nlohmann::json& capability,
                         const TaskDelegation::Emit& emit,
                         const TaskDelegation::Cancelled& cancelled) const;

 private:
  bool IsReady(const nlohmann::json& profile) const;
  bool AreNodesConnected(const nlohmann::json& nodes) const;
  static nlohmann::json ExecuteOnRuntime(const nlohmann::json& task,
                                         const nlohmann::json& profile,
                                         const nlohmann::json& body,
                                         const TaskDelegation::Emit& emit,
                                         const TaskDelegation::Cancelled& cancelled);
  // The PCM samples of the one field of the body.
  static std::string DecodePcm(const nlohmann::json& body);

  std::string database_;
  const TelemetryLiveStore& telemetry_;
  const ExecutorProfiles& profiles_;
  LocalExecutor local_;
};

}  // namespace naim::controller
