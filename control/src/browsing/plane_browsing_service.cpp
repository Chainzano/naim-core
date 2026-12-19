#include "naim/control/browsing/plane_browsing_service.h"

#include <algorithm>
#include <chrono>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/control/plane/plane_instance_target.h"
#include "naim/core/runtime_http_policy.h"
#include "naim/state/models.h"

namespace naim::controller {

namespace {

using nlohmann::json;

std::vector<std::pair<std::string, std::string>> DefaultJsonHeaders() {
  return {{"Content-Type", "application/json"}};
}

const InstanceSpec* FindBrowsingInstance(const DesiredState& desired_state) {
  const auto it = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [](const InstanceSpec& instance) { return instance.role == InstanceRole::Browsing; });
  if (it == desired_state.instances.end()) {
    return nullptr;
  }
  return &*it;
}

std::string NormalizeWebGatewayPathSuffix(const std::string& path_suffix) {
  if (path_suffix.empty() || path_suffix == "/") {
    return "/v1/webgateway";
  }
  if (path_suffix.front() == '/') {
    return "/v1/webgateway" + path_suffix;
  }
  return "/v1/webgateway/" + path_suffix;
}

RuntimeResult SendPlaneWebGatewayRequest(
    const std::string& db_path,
    const std::string& plane_name,
    const ControllerEndpointTarget& target,
    const std::string& method,
    const std::string& path,
    const std::string& body = "",
    const std::vector<std::pair<std::string, std::string>>& headers = {},
    int timeout_ms = 0) {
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
  request.policy = "webgateway";
  request.queue_name = "webgateway:" + plane_name;
  request.request_id = RuntimeProxyRequest::MakeId("webgateway-" + plane_name);
  request.subject = "webgateway runtime";
  request.timeout = naim::core::WebGatewayResponseTimeout(method) +
                    naim::core::kRuntimeProxyQueueAllowance;
  if (timeout_ms > 0) {
    request.timeout = std::min(request.timeout, std::chrono::milliseconds(timeout_ms));
  }
  return RuntimeProxyQueue(db_path).Send(request);
}

bool ProbeWebGatewayTargetOk(
    const std::string& db_path,
    const std::string& plane_name,
    const ControllerEndpointTarget& target) {
  try {
    const auto response =
        SendPlaneWebGatewayRequest(db_path, plane_name, target, "GET", "/health").AsAnswer();
    return response.status_code >= 200 && response.status_code < 300;
  } catch (...) {
    return false;
  }
}

}  // namespace

bool PlaneBrowsingService::IsEnabled(const DesiredState& desired_state) const {
  return desired_state.browsing.has_value() && desired_state.browsing->enabled;
}

std::optional<ControllerEndpointTarget> PlaneBrowsingService::ResolveTarget(
    const DesiredState& desired_state) const {
  const auto* browsing = FindBrowsingInstance(desired_state);
  return browsing == nullptr ? std::nullopt : PlaneInstanceTarget::Of(*browsing, nodes_);
}

nlohmann::json PlaneBrowsingService::BuildStatusPayload(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::optional<std::string>& plane_state) const {
  const bool enabled = IsEnabled(desired_state);
  const auto* browsing_instance = FindBrowsingInstance(desired_state);
  const auto target = ResolveTarget(desired_state);
  const bool running_plane = plane_state.has_value() && *plane_state == "running";
  const bool should_probe_runtime =
      enabled && running_plane && target.has_value() && !target->route_via_hostd_proxy;
  const bool ready =
      enabled && running_plane && target.has_value() &&
      (target->route_via_hostd_proxy ||
       ProbeWebGatewayTargetOk(db_path, desired_state.plane_name, *target));

  std::string reason = "ready";
  if (!enabled) {
    reason = "webgateway_disabled";
  } else if (!running_plane) {
    reason = "plane_not_running";
  } else if (!target.has_value()) {
    reason = "target_missing";
  } else if (!ready) {
    reason = "target_unreachable";
  }

  nlohmann::json payload = {
      {"status", "ok"},
      {"webgateway_enabled", enabled},
      {"webgateway_ready", ready},
      {"reason", reason},
      {"plane_name", desired_state.plane_name},
      {"plane_state", plane_state.has_value() ? nlohmann::json(*plane_state) : nlohmann::json(nullptr)},
      {"webgateway_container_name",
       browsing_instance != nullptr ? nlohmann::json(browsing_instance->name) : nlohmann::json(nullptr)},
      {"webgateway_target", target.has_value() ? nlohmann::json(target->raw) : nlohmann::json(nullptr)},
      {"webgateway_node_name",
       target.has_value() && !target->node_name.empty()
           ? nlohmann::json(target->node_name)
           : nlohmann::json(nullptr)},
      {"webgateway_route_mode",
       target.has_value() ? nlohmann::json(target->route_mode) : nlohmann::json(nullptr)},
      {"webgateway_status_source",
       target.has_value() && target->route_via_hostd_proxy
           ? nlohmann::json("node-aware-target")
           : nlohmann::json("runtime-probe")},
      {"browser_session_enabled",
       desired_state.browsing.has_value() && desired_state.browsing->policy.has_value()
           ? nlohmann::json(desired_state.browsing->policy->browser_session_enabled)
           : nlohmann::json(false)},
      {"rendered_browser_enabled",
       desired_state.browsing.has_value() && desired_state.browsing->policy.has_value()
           ? nlohmann::json(desired_state.browsing->policy->rendered_browser_enabled)
           : nlohmann::json(true)},
      {"login_enabled",
       desired_state.browsing.has_value() && desired_state.browsing->policy.has_value()
           ? nlohmann::json(desired_state.browsing->policy->login_enabled)
           : nlohmann::json(false)},
  };

  if (ready && should_probe_runtime) {
    try {
      const auto response = SendPlaneWebGatewayRequest(
          db_path,
          desired_state.plane_name,
          *target,
          "GET",
          "/v1/webgateway/status").AsAnswer();
      if (!response.body.empty()) {
        const auto runtime_status = nlohmann::json::parse(response.body, nullptr, false);
        if (runtime_status.is_object()) {
          for (const auto& [key, value] : runtime_status.items()) {
            payload[key] = value;
          }
        }
      }
    } catch (...) {
    }
  }
  return payload;
}

nlohmann::json PlaneBrowsingService::BuildStatusPayload(
    const DesiredState& desired_state,
    const std::optional<std::string>& plane_state) const {
  return BuildStatusPayload("", desired_state, plane_state);
}

std::optional<RuntimeResult> PlaneBrowsingService::ProxyPlaneBrowsingRequest(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::string& method,
    const std::string& path_suffix,
    const std::string& body,
    std::string* error_code,
    std::string* error_message,
    int timeout_ms) const {
  if (!IsEnabled(desired_state)) {
    if (error_code != nullptr) {
      *error_code = "webgateway_disabled";
    }
    if (error_message != nullptr) {
      *error_message = "webgateway is not enabled for this plane";
    }
    return std::nullopt;
  }
  const auto target = ResolveTarget(desired_state);
  if (!target.has_value()) {
    if (error_code != nullptr) {
      *error_code = "webgateway_target_missing";
    }
    if (error_message != nullptr) {
      *error_message = "webgateway service target is not available";
    }
    return std::nullopt;
  }

  try {
    return SendPlaneWebGatewayRequest(
        db_path,
        desired_state.plane_name,
        *target,
        method,
        NormalizeWebGatewayPathSuffix(path_suffix),
        body,
        DefaultJsonHeaders(),
        timeout_ms);
  } catch (const std::exception& error) {
    if (error_code != nullptr) {
      *error_code = "webgateway_upstream_failed";
    }
    if (error_message != nullptr) {
      *error_message = error.what();
    }
    return std::nullopt;
  }
}

std::optional<RuntimeResult> PlaneBrowsingService::ProxyPlaneBrowsingRequest(
    const DesiredState& desired_state,
    const std::string& method,
    const std::string& path_suffix,
    const std::string& body,
    std::string* error_code,
    std::string* error_message) const {
  return ProxyPlaneBrowsingRequest(
      "", desired_state, method, path_suffix, body, error_code, error_message);
}

}  // namespace naim::controller
