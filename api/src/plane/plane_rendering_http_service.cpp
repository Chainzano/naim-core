#include "naim/api/plane/plane_rendering_http_service.h"

#include <algorithm>

#include "naim/api/auth/administrator_request.h"
#include "naim/api/http/route_actions.h"
#include "naim/planning/compose_renderer.h"
#include "naim/planning/planner.h"
#include "naim/runtime/infer_runtime_config.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

PlaneRenderingHttpService::PlaneRenderingHttpService(AuthSupportService& auth_support,
                                                     const ControlNodeSettings& settings)
    : support_(auth_support, settings), compose_(settings.control.compose) {}

std::optional<HttpResponse> PlaneRenderingHttpService::TryHandle(
    const std::string& db_path, const std::string&, const RoutedRequest& request) const {
  static const RouteActions<Action> actions{
      {"planes.render.compose", &PlaneRenderingHttpService::Compose},
      {"planes.render.inference", &PlaneRenderingHttpService::Inference},
  };
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  try {
    ControllerStore store(db_path);
    store.Initialize();
    const auto* action = actions.Find(request);
    const AdministratorRequest administrator(support_, store, request.http(), action != nullptr,
                                             AdministratorRequest::Session::kPersonal);
    if (administrator.refusal()) {
      return administrator.refusal();
    }
    const auto state = store.LoadDesiredState(request.Argument("id"));
    if (!state) {
      return Refuse(404, "not_found", "plane not found");
    }
    return (this->**action)(*state, request.http());
  } catch (const std::exception& error) {
    return Refuse(500, "internal_error", error.what());
  }
}

HttpResponse PlaneRenderingHttpService::Compose(const DesiredState& state,
                                                const HttpRequest& request) const {
  const auto node = request.query_params.find("node");
  const bool one_node = node != request.query_params.end() && !node->second.empty();
  json nodes = json::array();
  for (const auto& plan : BuildNodeComposePlans(state, compose_)) {
    if (!one_node || plan.node_name == node->second) {
      nodes.push_back({{"node_name", plan.node_name}, {"compose", RenderComposeYaml(plan)}});
    }
  }
  if (one_node && nodes.empty()) {
    return Refuse(404, "not_found", "the plane does not use this node");
  }
  return Respond(200, {{"plane", state.plane_name}, {"nodes", std::move(nodes)}});
}

HttpResponse PlaneRenderingHttpService::Inference(const DesiredState& state,
                                                  const HttpRequest&) const {
  if (std::ranges::none_of(state.instances, [](const auto& instance) {
        return instance.role == InstanceRole::Infer;
      })) {
    return Refuse(409, "no_inference", "the plane has no inference runtime");
  }
  return Respond(200, {{"plane", state.plane_name},
                       {"config", json::parse(RenderInferRuntimeConfigJson(state))}});
}

HttpResponse PlaneRenderingHttpService::Refuse(int status, const std::string& code,
                                               const std::string& message) const {
  return Respond(status, {{"status", code}, {"message", message}});
}

HttpResponse PlaneRenderingHttpService::Respond(int status, const json& payload) const {
  return support_.build_json_response(status, payload, {{"Cache-Control", "no-store"}});
}

}  // namespace naim::controller
