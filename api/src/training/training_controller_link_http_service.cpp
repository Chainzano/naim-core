#include "naim/api/training/training_controller_link_http_service.h"

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_reply.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingControllerLinkHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  using Action = HttpResponse (*)(const TrainingControllerLinkService& links,
                                  const AuthCredentials& caller,
                                  const RoutedRequest& request);
  static const RouteActions<Action> actions{
      {"training.links.list",
       [](const TrainingControllerLinkService& links, const AuthCredentials& caller,
          const RoutedRequest&) {
         return TrainingHttpReply::Of(links.List(caller));
       }},
      {"training.links.identity",
       [](const TrainingControllerLinkService& links, const AuthCredentials& caller,
          const RoutedRequest&) {
         return TrainingHttpReply::Of(links.Identity(caller));
       }},
      {"training.links.create", &TrainingControllerLinkHttpService::Approve},
      {"training.links.revoke",
       [](const TrainingControllerLinkService& links, const AuthCredentials& caller,
          const RoutedRequest& request) {
         return TrainingHttpReply::Of(links.Revoke(caller, request.Argument("id")));
       }},
      {"training.links.check",
       [](const TrainingControllerLinkService& links, const AuthCredentials& caller,
          const RoutedRequest& request) {
         return TrainingHttpReply::Of(links.Check(caller, request.Argument("id")));
       }},
  };
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  const TrainingControllerLinkService links(db_path);
  const auto caller = AuthRequestCredentials::From(request.http());
  if (auto denied = links.CheckAccess(caller)) {
    return TrainingHttpReply::Of(*denied);
  }
  const auto id = request.arguments().find("id");
  const bool is_link = id == request.arguments().end() || id->second.size() == kFingerprintSize;
  const auto* action = actions.Find(request);
  if (action == nullptr || !is_link) {
    return TrainingHttpReply::Message(
        405, "Use the controller link list, identity, approval, check or revoke action.");
  }
  return (*action)(links, caller, request);
}

HttpResponse TrainingControllerLinkHttpService::Approve(const TrainingControllerLinkService& links,
                                                        const AuthCredentials& caller,
                                                        const RoutedRequest& request) {
  const auto& body = request.http().body;
  if (body.size() > 65536) {
    return TrainingHttpReply::Message(413, "Use a controller approval smaller than 64 KiB.");
  }
  const auto approval = nlohmann::json::parse(body, nullptr, false);
  if (approval.is_discarded()) {
    return TrainingHttpReply::Of(TrainingControllerLinkService::InvalidApproval());
  }
  return TrainingHttpReply::Of(links.Approve(caller, approval));
}

}  // namespace naim::controller
