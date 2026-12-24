#include "naim/api/delegation/gossip_http_route_handler.h"

#include "naim/api/http/route_actions.h"

#include <nlohmann/json.hpp>

#include <cstddef>

namespace naim::controller {
namespace {

// A full view is small (a bounded number of controllers); reject oversized
// bodies so a malformed peer cannot exhaust memory.
constexpr std::size_t kMaxGossipBodyBytes = 16 * 1024 * 1024;

HttpResponse JsonResponse(int status, const nlohmann::json& body) {
  return HttpResponse{status, "application/json", body.dump(),
                      {{"Cache-Control", "no-store"}}};
}

}  // namespace

GossipHttpRouteHandler::GossipHttpRouteHandler(GossipService* gossip)
    : gossip_(gossip) {}

std::optional<HttpResponse> GossipHttpRouteHandler::TryHandle(
    const std::string& db_path, const std::string& default_artifacts_root,
    const RoutedRequest& routed) const {
  (void)db_path;
  (void)default_artifacts_root;
  static const RouteActions<bool> exchange{{"peer.gossip", true}};
  if (!exchange.HasPath(routed)) {
    return std::nullopt;
  }
  const HttpRequest& request = routed.http();
  if (request.method != "POST") {
    return JsonResponse(405,
                        {{"message", "Use POST for the gossip exchange."}});
  }
  if (gossip_ == nullptr) {
    return JsonResponse(503, {{"message", "Gossip is not available."}});
  }
  if (request.body.size() > kMaxGossipBodyBytes) {
    return JsonResponse(413, {{"message", "The gossiped view is too large."}});
  }
  // A malformed body is treated as an empty view (a no-op merge): it never
  // crashes and never poisons the local view.
  nlohmann::json remote;
  try {
    remote = nlohmann::json::parse(request.body);
  } catch (const std::exception&) {
    remote = nlohmann::json::object();
  }
  return JsonResponse(200, gossip_->HandleExchange(remote));
}

}  // namespace naim::controller
