#pragma once

#include "communication/communication_http_support.h"
#include "http/controller_http_transport.h"
#include "http/controller_http_types.h"

#include <map>
#include <optional>
#include <string>

namespace naim::controller {

class ControllerConnectorService;

class CommunicationHttpService {
public:
  explicit CommunicationHttpService(CommunicationHttpSupport support,
                                    ControllerConnectorService& conenctor);

  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const HttpRequest& request) const;


  // Create-plane interception entry (needs artifacts_root from the route
  // handler, unavailable inside HandleRequest). Public so
  // CommunicationServiceHandler can call it with full handler args;
  // returns nullopt for the legacy local-only path.
  std::optional<HttpResponse> TryProxyPlaneCreateRequest(
      const std::string& db_path, const std::string& artifacts_root,
      const HttpRequest& request) const;
private:


  // Intercepts customer requests for delegated-away plans and redirects
  // them to the pair node through the connector (imitates a local call).
  // Returns nullopt when the request must follow the legacy local path.
  std::optional<HttpResponse> TryProxyDelegatedPlaneRequest(const HttpRequest& request) const;
  // Quiet delegation trigger: POST /api/v1/planes/<name>/start|stop and
  // DELETE /api/v1/planes/<name> go to the pair node when this node is
  // overloaded and a pair is ready. Returns nullopt for the legacy path.
  std::optional<HttpResponse> TryProxyPlaneLifecycleRequest(const HttpRequest& request) const;
  static std::optional<std::string> PlaneNameFromPath(const std::string& path);
  static std::optional<std::string> PlaneNameFromCreateBody(const std::string& body);


  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;


  CommunicationHttpSupport support_;
  ControllerConnectorService& connector_service_;

};
}