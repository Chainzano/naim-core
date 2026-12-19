#include "naim/control/skills/plane_skills_target_resolver.h"

#include <algorithm>
#include <chrono>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/control/plane/plane_instance_target.h"

namespace naim::controller {

std::vector<std::pair<std::string, std::string>>
PlaneSkillsTargetResolver::DefaultJsonHeaders() {
  return {{"Content-Type", "application/json"}};
}

const InstanceSpec* PlaneSkillsTargetResolver::FindSkillsInstance(
    const DesiredState& desired_state) {
  const auto it = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [](const InstanceSpec& instance) { return instance.role == InstanceRole::Skills; });
  if (it == desired_state.instances.end()) {
    return nullptr;
  }
  return &*it;
}

std::optional<ControllerEndpointTarget>
PlaneSkillsTargetResolver::ResolvePlaneLocalTarget(
    const DesiredState& desired_state,
    const ControllerNodeNames& nodes,
    InstanceRole role) {
  const auto instance = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [&](const InstanceSpec& candidate) { return candidate.role == role; });
  return instance == desired_state.instances.end() ? std::nullopt
                                                   : PlaneInstanceTarget::Of(*instance, nodes);
}

RuntimeResult PlaneSkillsTargetResolver::SendPlaneLocalRequest(
    const std::string& db_path,
    const std::string& plane_name,
    const ControllerEndpointTarget& target,
    const std::string& method,
    const std::string& path,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms,
    const std::string& policy) {
  if (!target.route_via_hostd_proxy) {
    return RuntimeResult::Answer(
        SendControllerHttpRequest(target, method, path, body, headers, timeout_ms));
  }
  RuntimeProxyRequest request;
  request.target = target;
  request.method = method;
  request.path = path;
  request.body = body;
  request.headers = headers;
  request.policy = policy;
  request.plane_name = plane_name;
  request.queue_name = policy + ":" + plane_name;
  request.request_id = RuntimeProxyRequest::MakeId(policy + "-" + plane_name);
  request.subject = "skills runtime";
  request.timeout = std::chrono::milliseconds(timeout_ms);
  return RuntimeProxyQueue(db_path).Send(request);
}

}  // namespace naim::controller
