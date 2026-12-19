#include "naim/api/scheduler/scheduler_http_service.h"

#include <stdexcept>
#include <utility>

#include "naim/api/http/route_actions.h"

namespace naim::controller {

using nlohmann::json;

SchedulerHttpService::SchedulerHttpService(
    const naim::controller::ControllerRequestSupport& controller_request_support,
    const naim::controller::ReadModelService& read_model_service,
    const naim::controller::AssignmentOrchestrationService& assignment_orchestration_service,
    const ISchedulerServiceFactory& scheduler_service_factory)
    : controller_request_support_(controller_request_support),
      read_model_service_(read_model_service),
      assignment_orchestration_service_(assignment_orchestration_service),
      scheduler_service_factory_(scheduler_service_factory) {}

HttpResponse SchedulerHttpService::BuildJsonResponse(
    int status_code,
    const json& payload,
    const std::map<std::string, std::string>& headers) const {
  return HttpResponse{
      status_code,
      "application/json",
      payload.dump(),
      headers,
  };
}

std::optional<std::string> SchedulerHttpService::FindQueryString(
    const HttpRequest& request,
    const std::string& key) const {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<int> SchedulerHttpService::FindQueryInt(
    const HttpRequest& request,
    const std::string& key) const {
  const auto value = FindQueryString(request, key);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return std::stoi(*value);
}

std::optional<HttpResponse> SchedulerHttpService::HandleRequest(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const naim::controller::RoutedRequest& request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"nodes.availability.list", &SchedulerHttpService::NodeAvailability},
      {"nodes.availability.set", &SchedulerHttpService::SetNodeAvailability},
      {"scheduler.tick", &SchedulerHttpService::Tick},
      {"scheduler.proposals.reconcile", &SchedulerHttpService::ReconcileProposals},
      {"scheduler.actions.reconcile", &SchedulerHttpService::ReconcileActions},
      {"scheduler.proposals.apply", &SchedulerHttpService::ApplyProposal},
      {"scheduler.actions.set-status", &SchedulerHttpService::SetActionStatus},
      {"scheduler.actions.evict", &SchedulerHttpService::EnqueueEviction},
      {"scheduler.actions.apply", &SchedulerHttpService::ApplyReadyAction},
  };
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return actions.HasPath(request)
               ? std::optional(BuildJsonResponse(405, json{{"status", "method_not_allowed"}}, {}))
               : std::nullopt;
  }
  try {
    return (this->**action)(db_path, default_artifacts_root, request.http());
  } catch (const std::exception& error) {
    return BuildJsonResponse(500,
                             json{{"status", "internal_error"},
                                  {"message", error.what()},
                                  {"path", request.http().path}},
                             {});
  }
}

naim::controller::SchedulerService SchedulerHttpService::Scheduler(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return scheduler_service_factory_.CreateSchedulerService(
      db_path,
      controller_request_support_.ResolveArtifactsRoot(
          FindQueryString(request, "artifacts_root"), default_artifacts_root));
}

HttpResponse SchedulerHttpService::BuildActionResponse(
    const naim::controller::ControllerActionResult& result) const {
  return BuildJsonResponse(200, naim::controller::BuildControllerActionPayload(result), {});
}

HttpResponse SchedulerHttpService::BuildMissingParameterResponse(const std::string& name) const {
  return BuildJsonResponse(
      400,
      json{{"status", "bad_request"},
           {"message", "missing required query parameter '" + name + "'"}},
      {});
}

HttpResponse SchedulerHttpService::NodeAvailability(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return BuildJsonResponse(
      200,
      read_model_service_.BuildNodeAvailabilityPayload(db_path, FindQueryString(request, "node")),
      {});
}

HttpResponse SchedulerHttpService::SetNodeAvailability(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  const auto node_name = FindQueryString(request, "node");
  if (!node_name.has_value()) {
    return BuildMissingParameterResponse("node");
  }
  const auto availability = FindQueryString(request, "availability");
  if (!availability.has_value()) {
    return BuildMissingParameterResponse("availability");
  }
  return BuildActionResponse(assignment_orchestration_service_.ExecuteSetNodeAvailabilityAction(
      db_path,
      *node_name,
      naim::ParseNodeAvailability(*availability),
      FindQueryString(request, "message")));
}

HttpResponse SchedulerHttpService::Tick(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteSchedulerTick());
}

HttpResponse SchedulerHttpService::ReconcileProposals(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteReconcileRebalanceProposals());
}

HttpResponse SchedulerHttpService::ReconcileActions(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteReconcileRolloutActions());
}

HttpResponse SchedulerHttpService::ApplyProposal(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  const auto worker_name = FindQueryString(request, "worker");
  if (!worker_name.has_value()) {
    return BuildMissingParameterResponse("worker");
  }
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteApplyRebalanceProposal(*worker_name));
}

HttpResponse SchedulerHttpService::SetActionStatus(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  const auto action_id = FindQueryInt(request, "id");
  if (!action_id.has_value()) {
    return BuildMissingParameterResponse("id");
  }
  const auto status = FindQueryString(request, "status");
  if (!status.has_value()) {
    return BuildMissingParameterResponse("status");
  }
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteSetRolloutActionStatus(
              *action_id, *status, FindQueryString(request, "message")));
}

HttpResponse SchedulerHttpService::EnqueueEviction(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  const auto action_id = FindQueryInt(request, "id");
  if (!action_id.has_value()) {
    return BuildMissingParameterResponse("id");
  }
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteEnqueueRolloutEviction(*action_id));
}

HttpResponse SchedulerHttpService::ApplyReadyAction(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  const auto action_id = FindQueryInt(request, "id");
  if (!action_id.has_value()) {
    return BuildMissingParameterResponse("id");
  }
  return BuildActionResponse(
      Scheduler(db_path, default_artifacts_root, request)
          .ExecuteApplyReadyRolloutAction(*action_id));
}

}  // namespace naim::controller
