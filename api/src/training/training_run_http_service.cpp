#include "naim/api/training/training_run_http_service.h"

#include <exception>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_access.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_caller.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

TrainingRunHttpService::TrainingRunHttpService(const TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingRunHttpService::TryHandle(const std::string& db_path,
                                                              const RoutedRequest& request) const {
  enum class Action { kList, kCreate };
  static const RouteActions<Action> actions{
      {"training.runs", Action::kList},
      {"training.run.create", Action::kCreate},
  };
  if (!actions.HasPath(request)) {
    return HandleRun(db_path, request);
  }
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return TrainingHttpReply::Message(405, "method not allowed");
  }
  const HttpRequest& http = request.http();
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(http));
  if (*action == Action::kList) {
    return TrainingHttpReply::Of(training_.ListRuns(caller, db_path, http.query_params));
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(http);
  } catch (const std::exception& error) {
    return TrainingHttpReply::Message(400, error.what());
  }
  return TrainingHttpReply::Of(training_.CreateRun(caller, db_path, body));
}

std::optional<HttpResponse> TrainingRunHttpService::HandleRun(const std::string& db_path,
                                                              const RoutedRequest& request) const {
  enum class Action { kRead, kRename, kStage, kStop, kResume, kHide, kFail };
  static const RouteActions<Action> actions{
      {"training.run.read", Action::kRead},
      {"training.run.rename", Action::kRename},
      {"training.run.stage.update", Action::kStage},
      {"training.stop", Action::kStop},
      {"training.resume", Action::kResume},
      {"training.run.hide", Action::kHide},
      {"training.run.fail", Action::kFail},
  };
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  const HttpRequest& http = request.http();
  const auto& id = request.Argument("id");
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return RejectRun(db_path, http, id, 405, "method not allowed");
  }
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(http));
  nlohmann::json body = nlohmann::json::object();
  if (*action == Action::kRename || *action == Action::kStage || *action == Action::kFail) {
    try {
      body = HttpMessageSupport::ParseJsonBody(http);
    } catch (const std::exception& error) {
      return RejectRun(db_path, http, id, 400, error.what());
    }
  }
  switch (*action) {
    case Action::kRead:
      return TrainingHttpReply::Of(training_.ReadRun(caller, db_path, id));
    case Action::kRename:
      return TrainingHttpReply::Of(training_.RenameRun(caller, db_path, id, body));
    case Action::kStage:
      return TrainingHttpReply::Of(
          training_.UpdateRunStage(caller, db_path, id, request.Argument("stage_id"), body));
    case Action::kStop:
      return TrainingHttpReply::Of(training_.ControlRun(caller, db_path, id, "stop", body));
    case Action::kResume:
      return TrainingHttpReply::Of(training_.ControlRun(caller, db_path, id, "resume", body));
    case Action::kHide:
      return TrainingHttpReply::Of(training_.ControlRun(caller, db_path, id, "hide", body));
    case Action::kFail:
      return TrainingHttpReply::Of(training_.ControlRun(caller, db_path, id, "fail", body));
  }
  throw std::logic_error("unknown action of a training run");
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
