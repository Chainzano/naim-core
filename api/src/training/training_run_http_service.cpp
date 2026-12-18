#include "naim/api/training/training_run_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_access.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_caller.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

namespace {

constexpr char kRoot[] = "/api/v1/training/runs";
constexpr char kStagePrefix[] = "stages/";

}  // namespace

TrainingRunHttpService::TrainingRunHttpService(const TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingRunHttpService::TryHandle(const std::string& db_path,
                                                              const HttpRequest& request) const {
  const std::string root = kRoot;
  if (request.path.starts_with(root + "/")) {
    return HandleRun(db_path, request);
  }
  if (request.path != root) {
    return std::nullopt;
  }
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(request));
  if (request.method == "GET") {
    return TrainingHttpReply::Of(training_.ListRuns(caller, db_path, request.query_params));
  }
  if (request.method != "POST") {
    return TrainingHttpReply::Message(405, "method not allowed");
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
  } catch (const std::exception& error) {
    return TrainingHttpReply::Message(400, error.what());
  }
  return TrainingHttpReply::Of(training_.CreateRun(caller, db_path, body));
}

HttpResponse TrainingRunHttpService::HandleRun(const std::string& db_path,
                                               const HttpRequest& request) const {
  const auto suffix = request.path.substr(std::string(kRoot).size() + 1);
  const auto slash = suffix.find('/');
  const auto id = suffix.substr(0, slash);
  const auto action = slash == std::string::npos ? std::string{} : suffix.substr(slash + 1);
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(request));
  if (request.method == "GET" && action.empty()) {
    return TrainingHttpReply::Of(training_.ReadRun(caller, db_path, id));
  }
  const bool rename = request.method == "PATCH" && action.empty();
  const bool stage = request.method == "PATCH" && action.starts_with(kStagePrefix);
  const bool control = request.method == "POST" && (action == "stop" || action == "resume" ||
                                                    action == "hide" || action == "fail");
  if (!rename && !stage && !control) {
    return RejectRun(db_path, request, id, 405, "method not allowed");
  }
  nlohmann::json body = nlohmann::json::object();
  // The stop, resume and hide actions ignore the body.
  if (!control || action == "fail") {
    try {
      body = HttpMessageSupport::ParseJsonBody(request);
    } catch (const std::exception& error) {
      return RejectRun(db_path, request, id, 400, error.what());
    }
  }
  if (rename) {
    return TrainingHttpReply::Of(training_.RenameRun(caller, db_path, id, body));
  }
  if (stage) {
    return TrainingHttpReply::Of(training_.UpdateRunStage(
        caller, db_path, id, action.substr(std::string(kStagePrefix).size()), body));
  }
  return TrainingHttpReply::Of(training_.ControlRun(caller, db_path, id, action, body));
}

HttpResponse TrainingRunHttpService::RejectRun(const std::string& db_path,
                                               const HttpRequest& request,
                                               const std::string& id,
                                               int status_code,
                                               const std::string& message) const {
  const auto run = training_.FindRun(
      TrainingCaller::Request(AuthRequestCredentials::From(request)), db_path,
      TrainingHttpAccess::Need(request), id);
  if (run.outcome != ServiceOutcome::Ok) {
    return TrainingHttpReply::Of(run);
  }
  return TrainingHttpReply::Message(status_code, message);
}

}  // namespace naim::controller
