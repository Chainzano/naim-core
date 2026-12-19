#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/delegation/local_executor.h"
#include "naim/control/delegation/task_delegation.h"

namespace naim::controller {

// One task that runs as a Training workflow of this Controller.
class TrainingTaskRun final {
 public:
  // Creates the draft of the workflow. `request` is the graph of the profile
  // with the input of the task.
  TrainingTaskRun(const LocalExecutor& local, nlohmann::json profile, const nlohmann::json& task,
                  nlohmann::json request);

  // Waits for the end of the workflow. A task that is cancelled or that fails
  // stops it. Throws TaskDelegationError.
  nlohmann::json Execute(const TaskDelegation::Emit& emit,
                         const TaskDelegation::Cancelled& cancelled);

 private:
  void Start(const TaskDelegation::Emit& emit) const;
  // The result of the complete workflow, or null for a cancelled task.
  nlohmann::json Follow(const TaskDelegation::Emit& emit,
                        const TaskDelegation::Cancelled& cancelled);
  // Waits until the workflow has stopped.
  void Stop();
  nlohmann::json ReadRun() const;
  nlohmann::json Result(const nlohmann::json& run) const;
  static double GpuBudgetHours(const nlohmann::json& profile, const nlohmann::json& task);
  static void CheckCapacity(const nlohmann::json& run);
  static bool HasEnded(const std::string& status);

  const LocalExecutor& local_;
  nlohmann::json profile_;
  std::string draft_id_;
  int revision_ = 0;
  std::string run_id_;
  bool ended_ = false;
};

}  // namespace naim::controller
