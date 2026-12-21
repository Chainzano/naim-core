#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/delegation/executor_profiles.h"
#include "naim/control/delegation/local_executor.h"
#include "naim/control/delegation/plane_executor_catalog.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/planning/node_selection_config.h"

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

  // The executor list this Controller advertises: the saved manual profiles
  // first, then the plane-derived catalog behind them (a manual profile with
  // the same runtime id wins). `left_out` collects the manual profiles that
  // are not valid.
  nlohmann::json Executors(nlohmann::json* left_out = nullptr) const;
  // The overload threshold the capabilities derive available_slots from: the
  // single policy source (NodeSelectionPolicyConfig), set at wiring time.
  void SetOverloadThreshold(double threshold) { overload_threshold_ = threshold; }
  // The plane-derived local executors and their runtime kill switch (wiring
  // sets both; disabled by default so an unwired Controller keeps the manual
  // registry as the only executor source).
  void SetPlaneExecutorPolicy(naim::PlaneExecutorPolicyConfig policy) {
    plane_executors_.SetPolicy(std::move(policy));
  }
  void SetPlaneExecutorsEnabled(bool enabled) { plane_executors_enabled_ = enabled; }

 private:
  bool IsReady(const nlohmann::json& profile) const;
  bool AreNodesConnected(const nlohmann::json& nodes) const;
  // The manual profiles merged with the plane-derived catalog (behind the
  // manual ones, deduplicated by runtime id; a derivation failure degrades
  // to the manual registry only).
  std::vector<nlohmann::json> MergedProfiles(nlohmann::json* left_out = nullptr) const;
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
  // The plane-derived executor catalog and its kill switch.
  PlaneExecutorCatalog plane_executors_;
  bool plane_executors_enabled_ = false;
  // The single overload-threshold source (NodeSelectionPolicyConfig default).
  double overload_threshold_ = naim::kDefaultOverloadThreshold;
  LocalExecutor local_;
};

}  // namespace naim::controller
