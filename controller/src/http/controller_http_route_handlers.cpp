#include "http/controller_http_route_handlers.h"
#include "telemetry/telemetry_live_store.h"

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
  return service_.HandleRequest(db_path, default_artifacts_root, request);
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

ProtocolRegistryHttpRouteHandler::ProtocolRegistryHttpRouteHandler(
    ProtocolRegistryService& service)
    : service_(service) {}

std::optional<HttpResponse> ProtocolRegistryHttpRouteHandler::TryHandle(
    const std::string&,
    const std::string&,
    const HttpRequest& request) const {
  return service_.HandleRequest(request);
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

#ifdef NAIM_FEATURE_DELEGATION
CommunicationServiceHandler::CommunicationServiceHandler(
  CommunicationHttpService &service)
  : service_(service) {

}

std::optional<HttpResponse>
CommunicationServiceHandler::TryHandle(const std::string &db_path,
                                       const std::string &default_artifacts_root,
                                       const HttpRequest &request) const
{
  // Create-plane interception first: POST /api/v1/planes needs artifacts_root
  // (unavailable inside HandleRequest), so it runs here with full handler args.
  if (auto created = service_.TryProxyPlaneCreateRequest(db_path,
                                                         default_artifacts_root,
                                                         request)) {
    return created;
  }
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
  if (request.path == "/api/v1/communication/ping") {
    return service_.HandleRequest(db_path, request);
  }

  return std::nullopt;
}
#endif  // NAIM_FEATURE_DELEGATION

}  // namespace naim::controller
