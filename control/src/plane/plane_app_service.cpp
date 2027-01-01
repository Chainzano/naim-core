#include "naim/control/plane/plane_app_service.h"

#include <algorithm>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/control/interaction/dispatch_execution_telemetry.h"
#include "naim/control/plane/plane_instance_target.h"

namespace naim::controller {

std::optional<RuntimeResult> PlaneAppService::Send(
    const std::string& db_path, const DesiredState& desired_state, const std::string& app_name,
    const std::string& method, const std::string& path_suffix, const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers) const {
  const auto* app = FindInstance(desired_state, app_name);
  const auto path = UpstreamPath(path_suffix);
  DispatchExecutionTelemetry telemetry(headers, desired_state.plane_name,
      path == "/v1/images/generations" ? "image" : "app", app);
  const auto target = app == nullptr ? std::nullopt : PlaneInstanceTarget::Of(*app, nodes_);
  if (!target.has_value()) {
    return std::nullopt;
  }
  if (!target->route_via_hostd_proxy) {
    auto response = SendControllerHttpRequest(*target, method, path, body, headers);
    telemetry.Report(response.status_code, true);
    return RuntimeResult::Answer(std::move(response));
  }
  const auto& plane_name = desired_state.plane_name;
  RuntimeProxyRequest request;
  request.target = *target;
  request.method = method;
  request.path = path;
  request.body = body;
  request.headers = headers;
  request.policy = "app";
  request.queue_name = "app:" + plane_name + ":" + app_name;
  request.request_id = RuntimeProxyRequest::MakeId("app-" + app_name + "-" + plane_name);
  request.subject = "app runtime";
  request.binary_body = true;
  request.timeout = std::chrono::seconds(30);
  auto result = RuntimeProxyQueue(db_path).Send(request);
  telemetry.Report(result.status_code(), !result.local());
  return result;
}

const InstanceSpec* PlaneAppService::FindInstance(const DesiredState& desired_state,
                                                  const std::string& app_name) {
  const auto app = std::ranges::find_if(desired_state.instances, [&](const InstanceSpec& item) {
    const auto name = item.environment.find("NAIM_APP_NAME");
    return item.role == InstanceRole::App && name != item.environment.end() &&
           name->second == app_name;
  });
  return app == desired_state.instances.end() ? nullptr : &*app;
}

std::string PlaneAppService::UpstreamPath(const std::string& path_suffix) {
  if (path_suffix.empty() || path_suffix == "/") {
    return "/health";
  }
  return path_suffix.front() == '/' ? path_suffix : "/" + path_suffix;
}

}  // namespace naim::controller
