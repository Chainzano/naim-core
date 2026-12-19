#pragma once

#include "naim/api/http/routed_request.h"

namespace naim::controller {

// Which check of the caller the router makes for a route.
class RouteAccess final {
 public:
  static constexpr const char* kPlaneCredentialMessage =
      "plane API requires a browser session or an access key with plane:access";

  enum class Check {
    // Not below /api/v1/: the health check and the files of the Web UI.
    kNone,
    // A session of a controller user or an access key with the scope of the
    // path. Each route that is not in the list of Of(), also an unknown path.
    // The router answers some routes before it uses this check, for example the
    // agents and the egress grants. Their handlers check the caller.
    kController,
    // As kController, before the handlers of the node agents. The other routes
    // below /api/v1/hostd check the signed session of the node agent.
    kNodeOperator,
    // A credential for the plane of the path.
    kPlane,
    // As kPlane. The office also opens some reads for its own scope.
    kPlaneOffice,
    // As kPlane, if the listener serves the WebGateway routes.
    kPlaneBrowsing,
    // Only the office of the plane.
    kPlaneReflection,
    // The checks of the Knowledge Vault.
    kKnowledgeVault,
    // The handler of the route checks the caller.
    kHandler,
  };

  static Check Of(const RoutedRequest& request);
};

}  // namespace naim::controller
