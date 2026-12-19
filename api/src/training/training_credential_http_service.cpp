#include "naim/api/training/training_credential_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_credential_service.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingCredentialHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  enum class Action { kList, kSave };
  static const RouteActions<Action> actions{
      {"training.credentials.list", Action::kList},
      {"training.credentials.save", Action::kSave},
  };
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return TrainingHttpReply::Message(405, "Use GET to list credentials or PUT to save a profile.");
  }
  const TrainingCredentialService credentials(db_path, hugging_face_);
  const auto caller = AuthRequestCredentials::From(request.http());
  if (*action == Action::kList) {
    return TrainingHttpReply::Of(credentials.List(caller));
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(request.http());
  } catch (const std::exception& error) {
    return TrainingHttpReply::Message(422, error.what());
  }
  return TrainingHttpReply::Of(credentials.Save(caller, request.Argument("id"), body));
}

}  // namespace naim::controller
