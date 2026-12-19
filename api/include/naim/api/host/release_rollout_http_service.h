#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/controller_http_route_handler.h"

namespace naim::controller {

// POST /api/v1/hostd/release-rollouts: updates the nodes and the Knowledge
// Vaults to a release. Only for an administrator with a browser session.
class ReleaseRolloutHttpService final : public IControllerHttpRouteHandler {
 public:
  ReleaseRolloutHttpService(AuthSupportService& auth_support, const ControlNodeSettings& settings);

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const std::string& default_artifacts_root,
                                        const RoutedRequest& request) const override;

 private:
  HttpResponse Start(const std::string& db_path, const HttpRequest& request) const;

  AuthHttpSupport support_;
};

}  // namespace naim::controller
