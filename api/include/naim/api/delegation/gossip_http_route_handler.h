#pragma once

#include <optional>
#include <string>

#include "naim/api/http/controller_http_route_handler.h"

#include "naim/control/planning/gossip_service.h"

namespace naim::controller {

// Pre-auth cross-controller route: POST /api/v1/gossip/exchange. A peer
// POSTs its gossiped view (a serialized GossipView); the handler merges it
// into the local GossipService's view and replies with the local (merged)
// view. Controllers do not hold operator credentials for peer-to-peer
// exchange, so this is a pre-auth route — the same class as the signed
// training-controller exchange. The handler only routes to the service; all
// merge/validation logic lives in GossipService::HandleExchange.
class GossipHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit GossipHttpRouteHandler(GossipService* gossip);

  std::optional<HttpResponse> TryHandle(
      const std::string& db_path, const std::string& default_artifacts_root,
      const RoutedRequest& routed) const override;

 private:
  GossipService* gossip_;
};

}  // namespace naim::controller
