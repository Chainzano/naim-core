#include "naim/control/host/host_assignment_job.h"

#include <nlohmann/json.hpp>

namespace naim::controller {

using nlohmann::json;

std::string HostAssignmentJob::Id(const naim::HostAssignment& assignment) {
  const json payload = json::parse(assignment.desired_state_json, nullptr, false);
  return payload.is_object() ? payload.value("job_id", std::string{}) : std::string{};
}

}  // namespace naim::controller
