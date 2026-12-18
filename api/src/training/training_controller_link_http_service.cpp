#include "naim/api/training/training_controller_link_http_service.h"

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_controller_link_service.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingControllerLinkHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string root = kRoot;
  if (request.path != root && !request.path.starts_with(root + "/")) {
    return std::nullopt;
  }
  if (request.path == root + "/exchange") {
    return std::nullopt;
  }
  const TrainingControllerLinkService links(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  if (auto denied = links.CheckAccess(caller)) {
    return TrainingHttpReply::Of(*denied);
  }
  if (request.method == "GET" && request.path == root) {
    return TrainingHttpReply::Of(links.List(caller));
  }
  if (request.method == "GET" && request.path == root + "/identity") {
    return TrainingHttpReply::Of(links.Identity(caller));
  }
  if (request.method == "POST" && request.path == root) {
    if (request.body.size() > 65536) {
      return TrainingHttpReply::Message(413, "Use a controller approval smaller than 64 KiB.");
    }
    const auto approval = nlohmann::json::parse(request.body, nullptr, false);
    if (approval.is_discarded()) {
      return TrainingHttpReply::Of(TrainingControllerLinkService::InvalidApproval());
    }
    return TrainingHttpReply::Of(links.Approve(caller, approval));
  }
  const auto suffix = request.path == root ? std::string{} : request.path.substr(root.size() + 1);
  if (request.method == "DELETE" && suffix.size() == 64) {
    return TrainingHttpReply::Of(links.Revoke(caller, suffix));
  }
  if (request.method == "POST" && suffix.ends_with("/check") && suffix.size() == 70) {
    return TrainingHttpReply::Of(links.Check(caller, suffix.substr(0, 64)));
  }
  return TrainingHttpReply::Message(
      405, "Use the controller link list, identity, approval, check or revoke action.");
}

}  // namespace naim::controller
