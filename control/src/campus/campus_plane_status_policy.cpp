#include "naim/control/campus/campus_plane_status_policy.h"

namespace naim::controller {

void CampusPlaneStatusPolicy::AddReasons(CampusPlaneStatus* status, const std::string& prefix,
                                         const std::vector<std::string>& names) {
  for (const auto& name : names) {
    status->reasons.push_back(prefix + ":" + name);
  }
}

CampusPlaneStatus CampusPlaneStatusPolicy::Evaluate(const CampusPlaneFacts& facts) const {
  CampusPlaneStatus status;
  if (facts.state != "running") {
    status.status = facts.state.empty() ? "unknown" : facts.state;
    return status;
  }
  AddReasons(&status, "node_offline", facts.offline_nodes);
  AddReasons(&status, "apply_failed", facts.failed_apply_nodes);
  AddReasons(&status, "instance_failed", facts.failed_instances);
  if (!status.reasons.empty()) {
    status.status = "alarm";
    return status;
  }
  if (facts.applied_generation < facts.generation) {
    status.status = "updating";
    status.reasons.push_back("generation:" + std::to_string(facts.applied_generation) + "/" +
                             std::to_string(facts.generation));
    return status;
  }
  AddReasons(&status, "instance_starting", facts.starting_instances);
  if (!status.reasons.empty()) {
    status.status = "starting";
    return status;
  }
  AddReasons(&status, "hot_node", facts.hot_nodes);
  status.status = status.reasons.empty() ? "ok" : "slow";
  return status;
}

bool CampusPlaneStatusPolicy::IsFailedPhase(const std::string& runtime_phase) const {
  return runtime_phase == "failed" || runtime_phase == "error";
}

}  // namespace naim::controller
