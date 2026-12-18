#include "naim/api/training/training_workflow_http_service.h"

#include <exception>
#include <string_view>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_access.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

namespace {

constexpr std::string_view kRoot = "/api/v1/training/";
constexpr std::string_view kExecutorPrefix = "executors/";
constexpr std::string_view kPlanPrefix = "plans/";
constexpr std::string_view kDraftPrefix = "drafts/";
constexpr std::string_view kRunPrefix = "runs/";
constexpr std::string_view kBlockPrefix = "blocks/";
constexpr std::string_view kRecoverSuffix = "/recover";
constexpr char kMethodNotAllowed[] = "Method not allowed.";
// The answer of these routes to a method that they do not have.
constexpr char kRunNotFound[] = "Run not found.";

}  // namespace

TrainingWorkflowHttpService::TrainingWorkflowHttpService(const TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingWorkflowHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (!request.path.starts_with(kRoot)) {
    return std::nullopt;
  }
  const auto suffix = request.path.substr(kRoot.size());
  if (auto response = HandleCatalog(db_path, request, suffix)) {
    return response;
  }
  if (auto response = HandlePlans(db_path, request, suffix)) {
    return response;
  }
  if (auto response = HandleDrafts(db_path, request, suffix)) {
    return response;
  }
  return HandleRuns(db_path, request, suffix);
}

std::optional<HttpResponse> TrainingWorkflowHttpService::HandleCatalog(
    const std::string& db_path,
    const HttpRequest& request,
    const std::string& suffix) const {
  const auto caller = AuthRequestCredentials::From(request);
  const bool read = request.method == "GET";
  if (suffix == "artifacts") {
    return read ? TrainingHttpReply::Of(training_.ListArtifacts(caller, db_path))
                : TrainingHttpReply::Message(404, kRunNotFound);
  }
  if (suffix == "blocks") {
    return read ? TrainingHttpReply::Of(training_.ListBlocks(caller, db_path))
                : TrainingHttpReply::Message(404, kRunNotFound);
  }
  if (suffix == "resources") {
    return read ? TrainingHttpReply::Of(training_.ListResources(caller, db_path))
                : TrainingHttpReply::Message(404, kRunNotFound);
  }
  const bool executor = suffix.starts_with(kExecutorPrefix);
  if (suffix == "executors" && read) {
    return TrainingHttpReply::Of(training_.ListExecutors(caller, db_path));
  }
  if (suffix == "runtime" && read) {
    return TrainingHttpReply::Of(training_.ReadRuntime(caller, db_path));
  }
  if (suffix != "runtime" && suffix != "executors" && !executor) {
    return std::nullopt;
  }
  if (request.method != "PUT") {
    return TrainingHttpReply::Message(405, suffix == "runtime"
                                               ? "Use GET or PUT for the Training runtime."
                                               : "Use PUT to register an executor version.");
  }
  nlohmann::json body;
  if (auto rejected = ParseBody(request, body)) {
    return rejected;
  }
  if (suffix == "runtime") {
    return TrainingHttpReply::Of(training_.UpdateRuntime(caller, db_path, body));
  }
  const auto id = executor ? suffix.substr(kExecutorPrefix.size()) : std::string{};
  return TrainingHttpReply::Of(training_.RegisterExecutor(caller, db_path, id, body));
}

std::optional<HttpResponse> TrainingWorkflowHttpService::HandlePlans(
    const std::string& db_path,
    const HttpRequest& request,
    const std::string& suffix) const {
  const auto caller = AuthRequestCredentials::From(request);
  if (suffix == "plans" && request.method == "GET") {
    return TrainingHttpReply::Of(training_.ListPlans(caller, db_path));
  }
  if (suffix != "plans" && !suffix.starts_with(kPlanPrefix)) {
    return std::nullopt;
  }
  if (suffix == "plans" || request.method != "POST") {
    return TrainingHttpReply::Message(404, kRunNotFound);
  }
  nlohmann::json body;
  if (auto rejected = ParseBody(request, body)) {
    return rejected;
  }
  return TrainingHttpReply::Of(
      training_.CreatePlanDraft(caller, db_path, suffix.substr(kPlanPrefix.size()), body));
}

std::optional<HttpResponse> TrainingWorkflowHttpService::HandleDrafts(
    const std::string& db_path,
    const HttpRequest& request,
    const std::string& suffix) const {
  if (suffix.starts_with(kDraftPrefix)) {
    const auto rest = suffix.substr(kDraftPrefix.size());
    const auto split = rest.find('/');
    return HandleDraft(db_path, request, rest.substr(0, split),
                       split == std::string::npos ? std::string{} : rest.substr(split + 1));
  }
  if (suffix != "drafts") {
    return std::nullopt;
  }
  const auto caller = AuthRequestCredentials::From(request);
  if (request.method == "GET") {
    return TrainingHttpReply::Of(training_.ListDrafts(caller, db_path));
  }
  if (request.method != "POST") {
    return TrainingHttpReply::Message(405, kMethodNotAllowed);
  }
  nlohmann::json body;
  if (auto rejected = ParseBody(request, body)) {
    return rejected;
  }
  return TrainingHttpReply::Of(training_.CreateDraft(caller, db_path, body));
}

HttpResponse TrainingWorkflowHttpService::HandleDraft(const std::string& db_path,
                                                      const HttpRequest& request,
                                                      const std::string& id,
                                                      const std::string& action) const {
  const auto caller = AuthRequestCredentials::From(request);
  if (request.method == "GET" && action.empty()) {
    return TrainingHttpReply::Of(training_.ReadDraft(caller, db_path, id));
  }
  if (request.method == "GET" && action == "estimate") {
    return TrainingHttpReply::Of(training_.EstimateDraft(caller, db_path, id));
  }
  const bool update = request.method == "PATCH" && action.empty();
  const bool check = request.method == "POST" && (action == "validate" || action == "start");
  if (!update && !check) {
    return Reject(training_.FindDraft(caller, db_path, TrainingHttpAccess::Need(request), id),
                  TrainingHttpReply::Message(405, kMethodNotAllowed));
  }
  nlohmann::json body;
  if (const auto rejected = ParseBody(request, body)) {
    return Reject(training_.FindDraft(caller, db_path, TrainingHttpAccess::Need(request), id), *rejected);
  }
  if (update) {
    return TrainingHttpReply::Of(training_.UpdateDraft(caller, db_path, id, body));
  }
  return TrainingHttpReply::Of(action == "start"
                                   ? training_.StartDraft(caller, db_path, id, body)
                                   : training_.ValidateDraft(caller, db_path, id, body));
}

std::optional<HttpResponse> TrainingWorkflowHttpService::HandleRuns(
    const std::string& db_path,
    const HttpRequest& request,
    const std::string& suffix) const {
  if (suffix == "runs/compare") {
    if (request.method != "POST") {
      return TrainingHttpReply::Message(404, kRunNotFound);
    }
    nlohmann::json body;
    if (auto rejected = ParseBody(request, body)) {
      return rejected;
    }
    return TrainingHttpReply::Of(
        training_.CompareRuns(AuthRequestCredentials::From(request), db_path, body));
  }
  if (!suffix.starts_with(kRunPrefix) ||
      (!suffix.ends_with("/snapshot") && !suffix.ends_with("/results") &&
       !suffix.ends_with("/notifications") && !suffix.ends_with(kRecoverSuffix) &&
       suffix.find("/cleanup/") == std::string::npos)) {
    return std::nullopt;
  }
  const auto rest = suffix.substr(kRunPrefix.size());
  const auto split = rest.find('/');
  return HandleRun(db_path, request, rest.substr(0, split), rest.substr(split + 1));
}

ServiceResult TrainingWorkflowHttpService::FindRun(const std::string& db_path,
                                                   const HttpRequest& request,
                                                   const std::string& id) const {
  auto run = training_.FindRun(TrainingCaller::Request(AuthRequestCredentials::From(request)),
                               db_path, TrainingHttpAccess::Need(request), id);
  if (run.outcome == ServiceOutcome::NotFound) {
    run.payload["message"] = kRunNotFound;
  }
  return run;
}

HttpResponse TrainingWorkflowHttpService::HandleRun(const std::string& db_path,
                                                    const HttpRequest& request,
                                                    const std::string& id,
                                                    const std::string& action) const {
  const auto caller = AuthRequestCredentials::From(request);
  if (request.method == "GET" && action == "notifications") {
    return TrainingHttpReply::Of(training_.ReadRunNotifications(caller, db_path, id));
  }
  if (request.method == "GET" && action == "snapshot") {
    return TrainingHttpReply::Of(training_.ReadRunSnapshot(caller, db_path, id));
  }
  if (request.method == "GET" && action == "results") {
    return TrainingHttpReply::Of(training_.ReadRunResults(caller, db_path, id));
  }
  const bool notify = request.method == "PUT" && action == "notifications";
  const bool recover = request.method == "POST" && action.starts_with(kBlockPrefix) &&
                       action.ends_with(kRecoverSuffix) &&
                       action.size() >= kBlockPrefix.size() + kRecoverSuffix.size();
  if (!notify && !recover) {
    return Reject(FindRun(db_path, request, id),
                  TrainingHttpReply::Message(405, kMethodNotAllowed));
  }
  nlohmann::json body;
  if (const auto rejected = ParseBody(request, body)) {
    return Reject(FindRun(db_path, request, id), *rejected);
  }
  if (notify) {
    return TrainingHttpReply::Of(training_.UpdateRunNotifications(caller, db_path, id, body));
  }
  const auto key = action.substr(
      kBlockPrefix.size(), action.size() - kBlockPrefix.size() - kRecoverSuffix.size());
  return TrainingHttpReply::Of(training_.RecoverBlock(caller, db_path, id, key, body));
}

std::optional<HttpResponse> TrainingWorkflowHttpService::ParseBody(const HttpRequest& request,
                                                                   nlohmann::json& body) {
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
    return std::nullopt;
  } catch (const std::exception& error) {
    return TrainingHttpReply::Message(422, error.what());
  }
}

HttpResponse TrainingWorkflowHttpService::Reject(const ServiceResult& read,
                                                 const HttpResponse& response) {
  return read.outcome == ServiceOutcome::Ok ? response : TrainingHttpReply::Of(read);
}

}  // namespace naim::controller
