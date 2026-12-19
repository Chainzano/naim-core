#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/control/infra/controller_action.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/read_model/read_model_service.h"
#include "naim/control/scheduler/assignment_orchestration_service.h"
#include "naim/control/scheduler/scheduler_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/models.h"

namespace naim::controller {

class ISchedulerServiceFactory {
 public:
  virtual ~ISchedulerServiceFactory() = default;
  virtual naim::controller::SchedulerService CreateSchedulerService(
      const std::string& db_path,
      const std::string& artifacts_root) const = 0;
};

class SchedulerHttpService {
 public:
  SchedulerHttpService(
      const naim::controller::ControllerRequestSupport& controller_request_support,
      const naim::controller::ReadModelService& read_model_service,
      const naim::controller::AssignmentOrchestrationService& assignment_orchestration_service,
      const ISchedulerServiceFactory& scheduler_service_factory);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;

 private:
  using Action = HttpResponse (SchedulerHttpService::*)(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;

  HttpResponse NodeAvailability(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse SetNodeAvailability(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse Tick(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse ReconcileProposals(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse ReconcileActions(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse ApplyProposal(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse SetActionStatus(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse EnqueueEviction(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse ApplyReadyAction(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;

  naim::controller::SchedulerService Scheduler(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const HttpRequest& request) const;
  HttpResponse BuildActionResponse(
      const naim::controller::ControllerActionResult& result) const;
  HttpResponse BuildMissingParameterResponse(const std::string& name) const;
  HttpResponse BuildJsonResponse(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers = {}) const;

  std::optional<std::string> FindQueryString(
      const HttpRequest& request,
      const std::string& key) const;

  std::optional<int> FindQueryInt(
      const HttpRequest& request,
      const std::string& key) const;

  const naim::controller::ControllerRequestSupport& controller_request_support_;
  const naim::controller::ReadModelService& read_model_service_;
  const naim::controller::AssignmentOrchestrationService& assignment_orchestration_service_;
  const ISchedulerServiceFactory& scheduler_service_factory_;
};

}  // namespace naim::controller
