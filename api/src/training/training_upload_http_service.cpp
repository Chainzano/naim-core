#include "naim/api/training/training_upload_http_service.h"

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_upload_service.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingUploadHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  using Action = ServiceResult (*)(const TrainingUploadService& uploads,
                                   const AuthCredentials& caller,
                                   const RoutedRequest& request,
                                   const nlohmann::json& body);
  static const RouteActions<Action> actions{
      {"training.uploads.list",
       [](const TrainingUploadService& uploads, const AuthCredentials& caller,
          const RoutedRequest&, const nlohmann::json&) {
         return uploads.List(caller);
       }},
      {"training.uploads.create",
       [](const TrainingUploadService& uploads, const AuthCredentials& caller,
          const RoutedRequest&, const nlohmann::json& body) {
         return uploads.Create(caller, body);
       }},
      {"training.uploads.read",
       [](const TrainingUploadService& uploads, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json&) {
         return uploads.Read(caller, request.Argument("id"));
       }},
      {"training.uploads.delete",
       [](const TrainingUploadService& uploads, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json&) {
         return uploads.Cancel(caller, request.Argument("id"));
       }},
      {"training.uploads.command",
       [](const TrainingUploadService& uploads, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json& body) {
         return uploads.Command(caller, request.Argument("id"),
                                request.Argument("action"), body);
       }},
  };
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  const HttpRequest& http = request.http();
  const TrainingUploadService uploads(db_path);
  const auto caller = AuthRequestCredentials::From(http);
  if (auto denied = uploads.CheckAccess(caller)) {
    return TrainingHttpReply::Of(*denied);
  }
  auto body = nlohmann::json::object();
  if (http.method == "POST" && !http.body.empty()) {
    body = nlohmann::json::parse(http.body, nullptr, false);
    if (body.is_discarded()) {
      return TrainingHttpReply::Of(TrainingUploadService::IncompleteBody());
    }
  }
  if (const auto* action = actions.Find(request)) {
    return TrainingHttpReply::Of((*action)(uploads, caller, request, body));
  }
  return TrainingHttpReply::Message(
      405, request.arguments().empty() ? "Use GET to list uploads or POST to create one."
                                       : "Use a supported upload action.");
}

}  // namespace naim::controller
