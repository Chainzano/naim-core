#pragma once

#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/delegation/executor_profiles.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/control/delegation/task_executor.h"
#include "naim/control/infra/service_result.h"
#include "naim/planning/node_freshness.h"
#include "naim/planning/node_selection_config.h"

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

  // The registry the ACCEPTED peer load reports are recorded into (task 08).
  // Shared with the L2 snapshot source so discovered peers carry their
  // validated self-reported load instead of stale placeholders.
  naim::NodeLoadRegistry &peer_loads() { return *peer_loads_; }
  // The node name the controller's own per-node load report carries. The
  // wiring sets it to the controller's GOSSIP identity so the L2 snapshot
  // source (which keys peers by that name) can prefer the validated report;
  // unset -> the report names the delegation fingerprint.
  void SetSelfReportNodeName(std::string name) {
    self_report_node_name_ = std::move(name);
  }
  // The overload threshold the capabilities derive available_slots from: the
  // single policy source (NodeSelectionPolicyConfig), set at wiring time.
  void SetOverloadThreshold(double threshold) {
    executor_.SetOverloadThreshold(threshold);
  }
  // The plane-derived local executors and their runtime kill switch (wiring
  // sets both; disabled by default).
  void SetPlaneExecutorPolicy(naim::PlaneExecutorPolicyConfig policy) {
    executor_.SetPlaneExecutorPolicy(std::move(policy));
  }
  void SetPlaneExecutorsEnabled(bool enabled) {
    executor_.SetPlaneExecutorsEnabled(enabled);
  }
  // The advertised executor list: the manual profiles first, the
  // plane-derived catalog behind them. `left_out` collects the invalid
  // manual profiles.
  nlohmann::json Executors(nlohmann::json* left_out = nullptr) {
    return executor_.Executors(left_out);
  }

 private:
  static std::string PeerLabel(const std::string& endpoint);
  // The controller's own per-node load report, attached to the capabilities
  // response as the ADDITIVE `node_load_report` field.
  nlohmann::json NodeLoadReport();

  ExecutorProfiles profiles_;
  TaskExecutor executor_;
  const TelemetryLiveStore &telemetry_;
  // Declared before tasks_: the delegation consumer needs the registry at
  // construction (it records accepted peer reports into it).
  std::unique_ptr<naim::NodeLoadRegistry> peer_loads_;
  // The gossip identity the controller's own load report names (set at
  // wiring time; empty -> the delegation fingerprint).
  std::string self_report_node_name_;
  // Last, because its workers use the members above.
  TaskDelegation tasks_;
};

}  // namespace naim::controller
