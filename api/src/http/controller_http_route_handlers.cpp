#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/api/training/training_budget_http_service.h"
#include "naim/api/training/training_controller_link_http_service.h"
#include "naim/api/training/training_credential_http_service.h"
#include "naim/api/training/training_job_http_service.h"
#include "naim/api/training/training_run_http_service.h"
#include "naim/api/training/training_run_storage_http_service.h"
#include "naim/api/training/training_storage_http_service.h"
#include "naim/api/training/training_upload_http_service.h"
#include "naim/api/training/training_workflow_http_service.h"
#include "naim/control/telemetry/telemetry_live_store.h"

namespace naim::controller {

AuthHttpRouteHandler::AuthHttpRouteHandler(AuthHttpService& service) : service_(service) {}

std::optional<HttpResponse> AuthHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, request);
}


HostdHttpRouteHandler::HostdHttpRouteHandler(HostdHttpService& service) : service_(service) {}

std::optional<HttpResponse> HostdHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, request);
}


BundleHttpRouteHandler::BundleHttpRouteHandler(BundleHttpService& service) : service_(service) {}

std::optional<HttpResponse> BundleHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, default_artifacts_root, request);
}


ModelLibraryHttpRouteHandler::ModelLibraryHttpRouteHandler(ModelLibraryHttpService& service)
    : service_(service) {}

std::optional<HttpResponse> ModelLibraryHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, request);
}


TrainingHttpRouteHandler::TrainingHttpRouteHandler(TrainingService& service)
    : service_(service) {}

std::optional<HttpResponse> TrainingHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  if (auto response = TrainingControllerLinkHttpService().TryHandle(db_path, request)) {
    return response;
  }
  if (auto response = TrainingBudgetHttpService().TryHandle(db_path, request)) {
    return response;
  }
  if (auto response = TrainingCredentialHttpService().TryHandle(db_path, request)) {
    return response;
  }
  if (auto response = TrainingStorageHttpService().TryHandle(db_path, request)) {
    return response;
  }
  if (auto response = TrainingUploadHttpService().TryHandle(db_path, request)) {
    return response;
  }
  if (auto response =
          TrainingJobHttpService(service_).TryHandle(db_path, default_artifacts_root, request)) {
    return response;
  }
  if (auto response = TrainingRunStorageHttpService().TryHandle(db_path, request)) {
    return response;
  }
  if (auto response = TrainingWorkflowHttpService(service_).TryHandle(db_path, request)) {
    return response;
  }
  return TrainingRunHttpService(service_).TryHandle(db_path, request);
}

KnowledgeVaultHttpRouteHandler::KnowledgeVaultHttpRouteHandler(
    KnowledgeVaultHttpService& service)
    : service_(service) {}

std::optional<HttpResponse> KnowledgeVaultHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, request);
}


PlaneHttpRouteHandler::PlaneHttpRouteHandler(PlaneHttpService& service) : service_(service) {}

std::optional<HttpResponse> PlaneHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, default_artifacts_root, request);
}

SkillsFactoryHttpRouteHandler::SkillsFactoryHttpRouteHandler(
    SkillsFactoryHttpService& service)
    : service_(service) {}

std::optional<HttpResponse> SkillsFactoryHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, default_artifacts_root, request);
}

ReadModelHttpRouteHandler::ReadModelHttpRouteHandler(ReadModelHttpService& service)
    : service_(service) {}

std::optional<HttpResponse> ReadModelHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, request);
}

SchedulerHttpRouteHandler::SchedulerHttpRouteHandler(SchedulerHttpService& service)
    : service_(service) {}

std::optional<HttpResponse> SchedulerHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, default_artifacts_root, request);
}

MaglevDeviceHttpRouteHandler::MaglevDeviceHttpRouteHandler(
    MaglevDeviceHttpService& service)
    : service_(service) {}

std::optional<HttpResponse> MaglevDeviceHttpRouteHandler::TryHandle(
    const std::string& db_path,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(db_path, request);
}

CommunicationServiceHandler::CommunicationServiceHandler(
  CommunicationHttpService &service)
  : service_(service) {

}

std::optional<HttpResponse>
CommunicationServiceHandler::TryHandle(const std::string &db_path,
                                       const std::string &/*default_artifacts_root*/,
                                       const HttpRequest &request) const
{
  return service_.HandleRequest(db_path, request);
}

CommunicationServiceHandlerPreAuth::CommunicationServiceHandlerPreAuth(
  CommunicationHttpService &service)
  : service_(service) {

}

std::optional<HttpResponse>
CommunicationServiceHandlerPreAuth::TryHandle(const std::string &db_path,
                                       const std::string &/*default_artifacts_root*/,
                                       const HttpRequest &request) const
{
  if (request.path.starts_with("/api/v1/delegation")) {
    return service_.HandleRequest(db_path, request);
  }

  return std::nullopt;
}

}  // namespace naim::controller
