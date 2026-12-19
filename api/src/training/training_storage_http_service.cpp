#include "naim/api/training/training_storage_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_storage_service.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingStorageHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  using Action = HttpResponse (*)(const std::string& db_path, const RoutedRequest& request);
  static const RouteActions<Action> actions{
      {"storage.policy.read", &TrainingStorageHttpService::HandlePolicy},
      {"storage.policy.update", &TrainingStorageHttpService::HandlePolicy},
      {"storage.browse", &TrainingStorageHttpService::HandleBrowse},
      {"storage.listing", &TrainingStorageHttpService::HandleListing},
  };
  const auto* action = actions.FindPath(request);
  return action != nullptr ? std::optional((*action)(db_path, request)) : std::nullopt;
}

HttpResponse TrainingStorageHttpService::HandlePolicy(const std::string& db_path,
                                                      const RoutedRequest& routed) {
  const HttpRequest& request = routed.http();
  const TrainingStorageService storage(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  const auto& node = routed.Argument("id");
  if (request.method == "PUT") {
    nlohmann::json policy;
    try {
      policy = HttpMessageSupport::ParseJsonBody(request);
    } catch (const std::exception& error) {
      const auto checked = storage.ReadPolicy(caller, node);
      return checked.outcome == ServiceOutcome::Ok
                 ? TrainingHttpReply::Message(422, error.what())
                 : TrainingHttpReply::Of(checked);
    }
    return TrainingHttpReply::Of(storage.UpdatePolicy(caller, node, policy));
  }
  const auto policy = storage.ReadPolicy(caller, node);
  if (request.method == "GET" || policy.outcome != ServiceOutcome::Ok) {
    return TrainingHttpReply::Of(policy);
  }
  return TrainingHttpReply::Message(405, "Use GET or PUT for storage policy.");
}

HttpResponse TrainingStorageHttpService::HandleBrowse(const std::string& db_path,
                                                      const RoutedRequest& routed) {
  const HttpRequest& request = routed.http();
  const TrainingStorageService storage(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  if (request.method != "POST") {
    return TrainingHttpReply::Message(405, "Use POST to browse storage.");
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
  } catch (const std::exception& error) {
    return TrainingHttpReply::Message(422, error.what());
  }
  return TrainingHttpReply::Of(storage.Browse(caller, body));
}

HttpResponse TrainingStorageHttpService::HandleListing(const std::string& db_path,
                                                       const RoutedRequest& routed) {
  if (routed.http().method != "GET") {
    return TrainingHttpReply::Message(405, "Use GET to read a storage listing.");
  }
  return TrainingHttpReply::Of(TrainingStorageService(db_path).Listing(
      AuthRequestCredentials::From(routed.http()), routed.Argument("id")));
}

}  // namespace naim::controller
