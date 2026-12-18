#include "naim/api/training/training_upload_http_service.h"

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_upload_service.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingUploadHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string prefix = "/api/v1/training/uploads";
  if (request.path != prefix && !request.path.starts_with(prefix + "/")) {
    return std::nullopt;
  }
  const TrainingUploadService uploads(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  if (auto denied = uploads.CheckAccess(caller)) {
    return TrainingHttpReply::Of(*denied);
  }
  auto body = nlohmann::json::object();
  if (request.method == "POST" && !request.body.empty()) {
    body = nlohmann::json::parse(request.body, nullptr, false);
    if (body.is_discarded()) {
      return TrainingHttpReply::Of(TrainingUploadService::IncompleteBody());
    }
  }
  if (request.path == prefix) {
    if (request.method == "GET") {
      return TrainingHttpReply::Of(uploads.List(caller));
    }
    if (request.method == "POST") {
      return TrainingHttpReply::Of(uploads.Create(caller, body));
    }
    return TrainingHttpReply::Message(405, "Use GET to list uploads or POST to create one.");
  }
  const auto suffix = request.path.substr(prefix.size() + 1);
  const auto separator = suffix.find('/');
  const auto id = suffix.substr(0, separator);
  if (separator == std::string::npos && request.method == "GET") {
    return TrainingHttpReply::Of(uploads.Read(caller, id));
  }
  if (separator == std::string::npos && request.method == "DELETE") {
    return TrainingHttpReply::Of(uploads.Cancel(caller, id));
  }
  if (separator != std::string::npos && request.method == "POST") {
    return TrainingHttpReply::Of(
        uploads.Command(caller, id, suffix.substr(separator + 1), body));
  }
  return TrainingHttpReply::Message(405, "Use a supported upload action.");
}

}  // namespace naim::controller
