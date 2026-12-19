#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/controller_http_route_handler.h"

namespace naim::controller {

// The files that a node makes from the stored desired state of a plane:
// /api/v1/planes/<plane>/rendering. They can contain credentials, so only an
// administrator with a browser session can read them.
class PlaneRenderingHttpService final : public IControllerHttpRouteHandler {
 public:
  PlaneRenderingHttpService(AuthSupportService& auth_support, const ControlNodeSettings& settings);

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const std::string& default_artifacts_root,
                                        const RoutedRequest& request) const override;

 private:
  using Action = HttpResponse (PlaneRenderingHttpService::*)(const DesiredState& state,
                                                             const HttpRequest& request) const;

  HttpResponse Compose(const DesiredState& state, const HttpRequest& request) const;
  HttpResponse Inference(const DesiredState& state, const HttpRequest& request) const;
  HttpResponse Refuse(int status, const std::string& code, const std::string& message) const;
  HttpResponse Respond(int status, const nlohmann::json& payload) const;

  AuthHttpSupport support_;
  const ComposeSettings& compose_;
};

}  // namespace naim::controller
