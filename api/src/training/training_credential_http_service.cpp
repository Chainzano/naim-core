#include "naim/api/training/training_credential_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_credential_service.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingCredentialHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string prefix = "/api/v1/training/credentials";
  if (request.path != prefix && !request.path.starts_with(prefix + "/")) {
    return std::nullopt;
  }
  const TrainingCredentialService credentials(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  if (request.path == prefix && request.method == "GET") {
    return TrainingHttpReply::Of(credentials.List(caller));
  }
  if (request.path.starts_with(prefix + "/") && request.method == "PUT") {
    nlohmann::json body;
    try {
      body = HttpMessageSupport::ParseJsonBody(request);
    } catch (const std::exception& error) {
      return TrainingHttpReply::Message(422, error.what());
    }
    return TrainingHttpReply::Of(
        credentials.Save(caller, request.path.substr(prefix.size() + 1), body));
  }
  return TrainingHttpReply::Message(405, "Use GET to list credentials or PUT to save a profile.");
}

}  // namespace naim::controller
