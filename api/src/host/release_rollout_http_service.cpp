#include "naim/api/host/release_rollout_http_service.h"

#include <stdexcept>

#include "naim/api/auth/administrator_request.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/host/managed_release_rollout.h"
#include "naim/control/host/release_images.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

ReleaseRolloutHttpService::ReleaseRolloutHttpService(AuthSupportService& auth_support,
                                                     const ControlNodeSettings& settings)
    : support_(auth_support, settings) {}

std::optional<HttpResponse> ReleaseRolloutHttpService::TryHandle(
    const std::string& db_path, const std::string&, const RoutedRequest& request) const {
  static const RouteActions<bool> route{{"nodes.release.rollout", true}};
  if (!route.HasPath(request)) {
    return std::nullopt;
  }
  try {
    return Start(db_path, request.http());
  } catch (const std::invalid_argument& error) {
    return support_.build_json_response(
        400, {{"status", "bad_request"}, {"message", error.what()}}, {});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500, {{"status", "internal_error"}, {"message", error.what()}}, {});
  }
}

HttpResponse ReleaseRolloutHttpService::Start(const std::string& db_path,
                                              const HttpRequest& request) const {
  ControllerStore store(db_path);
  store.Initialize();
  const AdministratorRequest administrator(support_, store, request, request.method == "POST",
                                           AdministratorRequest::Session::kPersonal);
  if (administrator.refusal()) {
    return *administrator.refusal();
  }
  const auto body = json::parse(request.body, nullptr, false);
  if (!body.is_object() || !body.contains("manifest")) {
    throw std::invalid_argument("send a JSON object with the release manifest in 'manifest'");
  }
  const auto message = body.value("message", json());
  if (!message.is_null() && !message.is_string()) {
    throw std::invalid_argument("message must be a string");
  }
  const auto& manifest = body.at("manifest");
  const ReleaseImages images(manifest);
  // The record comes first: without it, no node gets an update.
  const auto& actor = administrator.actor();
  store.InsertAuthAuditEvent({0, "release.rollout", "requested", actor.user_id, "", actor.origin,
                              json{{"release_tag", images.tag()}}.dump(), ""});
  return support_.build_json_response(
      202,
      ManagedReleaseRollout(db_path).Start(
          manifest, "controller API",
          message.is_null() ? std::nullopt : std::optional(message.get<std::string>())),
      {});
}

}  // namespace naim::controller
