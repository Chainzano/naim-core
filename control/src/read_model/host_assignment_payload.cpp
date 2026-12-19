#include "naim/control/read_model/host_assignment_payload.h"

#include "naim/core/runtime_http_policy.h"
#include "naim/state/state_json.h"

namespace naim::controller {

using nlohmann::json;

json HostAssignmentPayload::Of(const naim::HostAssignment& assignment) {
  return json{
      {"id", assignment.id},
      {"node_name", assignment.node_name},
      {"plane_name", assignment.plane_name},
      {"desired_generation", assignment.desired_generation},
      {"attempt_count", assignment.attempt_count},
      {"max_attempts", assignment.max_attempts},
      {"assignment_type", assignment.assignment_type},
      {"status", naim::ToString(assignment.status)},
      {"status_message", assignment.status_message},
      {"progress", Progress(assignment)},
      {"artifacts_root", assignment.artifacts_root},
      {"instance_count", InstanceCount(assignment)},
  };
}

bool HostAssignmentPayload::HasPlaneState(std::string_view assignment_type) {
  return assignment_type == "apply-node-state" || assignment_type == "drain-node-state" ||
         assignment_type == "stop-plane-state" || assignment_type == "delete-plane-state" ||
         assignment_type == "evict-workers";
}

json HostAssignmentPayload::InstanceCount(const naim::HostAssignment& assignment) {
  if (!HasPlaneState(assignment.assignment_type)) {
    return nullptr;
  }
  return naim::DeserializeDesiredStateJson(assignment.desired_state_json).instances.size();
}

json HostAssignmentPayload::Progress(const naim::HostAssignment& assignment) {
  if (assignment.progress_json.empty() || assignment.progress_json == "{}") {
    return nullptr;
  }
  auto progress = json::parse(assignment.progress_json);
  if (progress.is_object() && naim::core::IsRuntimeRequestAssignment(assignment.assignment_type)) {
    progress.erase("response");
    progress.erase("stream");
  }
  return progress;
}

}  // namespace naim::controller
