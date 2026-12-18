#include "naim/api/training/training_storage_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_storage_service.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

namespace {

constexpr char kPolicyPrefix[] = "/api/v1/training/storage/policy/";
constexpr char kBrowsePrefix[] = "/api/v1/training/storage/browse";

}  // namespace

std::optional<HttpResponse> TrainingStorageHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string browse = kBrowsePrefix;
  if (request.path.starts_with(kPolicyPrefix)) {
    return HandlePolicy(db_path, request);
  }
  if (request.path == browse || request.path.starts_with(browse + "/")) {
    return HandleBrowse(db_path, request);
  }
  return std::nullopt;
}

HttpResponse TrainingStorageHttpService::HandlePolicy(const std::string& db_path,
                                                      const HttpRequest& request) {
  const TrainingStorageService storage(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  const auto node = request.path.substr(std::string(kPolicyPrefix).size());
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
                                                      const HttpRequest& request) {
  const TrainingStorageService storage(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  const std::string browse = kBrowsePrefix;
  if (request.path == browse) {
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
  if (request.method != "GET") {
    return TrainingHttpReply::Message(405, "Use GET to read a storage listing.");
  }
  return TrainingHttpReply::Of(storage.Listing(caller, request.path.substr(browse.size() + 1)));
}

}  // namespace naim::controller
