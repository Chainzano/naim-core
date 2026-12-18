#include "naim/api/training/training_run_storage_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_access.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

namespace {

constexpr std::string_view kRunPrefix = "/api/v1/training/runs/";
constexpr std::string_view kStorage = "/storage/";
constexpr std::string_view kCleanup = "/cleanup/";

}  // namespace

std::optional<HttpResponse> TrainingRunStorageHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (!request.path.starts_with(kRunPrefix)) {
    return std::nullopt;
  }
  const auto suffix = request.path.substr(kRunPrefix.size());
  const TrainingRunStorageService storage(db_path);
  if (const auto split = suffix.find(kStorage); split != std::string::npos) {
    return HandleStorage(storage, request, suffix.substr(0, split),
                         suffix.substr(split + kStorage.size()));
  }
  const auto split = suffix.find(kCleanup);
  if (split != std::string::npos && split == suffix.find('/')) {
    return HandleCleanup(storage, request, suffix.substr(0, split),
                         suffix.substr(split + kCleanup.size()));
  }
  return std::nullopt;
}

HttpResponse TrainingRunStorageHttpService::HandleStorage(const TrainingRunStorageService& storage,
                                                          const HttpRequest& request,
                                                          const std::string& run_id,
                                                          const std::string& action) {
  const auto caller = AuthRequestCredentials::From(request);
  if (request.method == "GET" && action == "status") {
    return TrainingHttpReply::Of(storage.Nodes(caller, run_id));
  }
  if (request.method == "GET" && action == "retention") {
    return TrainingHttpReply::Of(storage.Retention(caller, run_id));
  }
  if (request.method == "POST" && action == "plan") {
    return TrainingHttpReply::Of(storage.Plan(caller, run_id));
  }
  if (request.method != "POST" ||
      (action != "inspect" && action != "release" && action != "execute" && action != "cancel" &&
       action != "status")) {
    return Reject(storage, request, run_id, 405, "Use storage status, plan or execute.");
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
  } catch (const std::exception& error) {
    if (request.mcp_identity && (action == "inspect" || action == "release")) {
      // The operation refuses an MCP key before it reads the body.
      return TrainingHttpReply::Of(storage.Inspect(caller, run_id, nlohmann::json::object()));
    }
    return Reject(storage, request, run_id, 422, error.what());
  }
  if (action == "inspect") {
    return TrainingHttpReply::Of(storage.Inspect(caller, run_id, body));
  }
  if (action == "release") {
    return TrainingHttpReply::Of(storage.Release(caller, run_id, body));
  }
  if (action == "execute") {
    return TrainingHttpReply::Of(storage.Execute(caller, run_id, body));
  }
  if (action == "cancel") {
    return TrainingHttpReply::Of(storage.Cancel(caller, run_id, body));
  }
  return TrainingHttpReply::Of(storage.Status(caller, run_id, body));
}

HttpResponse TrainingRunStorageHttpService::HandleCleanup(const TrainingRunStorageService& storage,
                                                          const HttpRequest& request,
                                                          const std::string& run_id,
                                                          const std::string& action) {
  if (request.method != "POST" ||
      (action != "plan" && action != "execute" && action != "status")) {
    return Reject(storage, request, run_id, 405, "Use cleanup plan, execute or status.");
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
  } catch (const std::exception& error) {
    return Reject(storage, request, run_id, 422, error.what());
  }
  const auto caller = AuthRequestCredentials::From(request);
  if (action == "plan") {
    return TrainingHttpReply::Of(storage.CleanupPlan(caller, run_id, body));
  }
  if (action == "execute") {
    return TrainingHttpReply::Of(storage.CleanupExecute(caller, run_id, body));
  }
  return TrainingHttpReply::Of(storage.CleanupStatus(caller, run_id, body));
}

HttpResponse TrainingRunStorageHttpService::Reject(const TrainingRunStorageService& storage,
                                                   const HttpRequest& request,
                                                   const std::string& run_id,
                                                   int status_code,
                                                   const std::string& message) {
  const bool change = TrainingHttpAccess::Need(request) != TrainingAccess::Need::Read;
  if (const auto denied =
          storage.CheckAccess(AuthRequestCredentials::From(request), run_id, change)) {
    return TrainingHttpReply::Of(*denied);
  }
  return TrainingHttpReply::Message(status_code, message);
}

}  // namespace naim::controller
