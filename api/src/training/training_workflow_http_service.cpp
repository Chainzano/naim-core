#include "naim/api/training/training_workflow_http_service.h"

#include <exception>
#include <utility>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_access.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

namespace {

constexpr char kMethodNotAllowed[] = "Method not allowed.";
// The answer of these routes to a method that they do not have.
constexpr char kRunNotFound[] = "Run not found.";

}  // namespace

TrainingWorkflowHttpService::TrainingWorkflowHttpService(const TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingWorkflowHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  using Action = ServiceResult (*)(const TrainingService& training,
                                   const AuthCredentials& caller,
                                   const std::string& db_path,
                                   const RoutedRequest& request,
                                   const nlohmann::json& body);
  static const RouteActions<Action> reads{
      {"training.artifacts",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ListArtifacts(caller, db_path);
       }},
      {"training.blocks",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ListBlocks(caller, db_path);
       }},
      {"training.resources",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ListResources(caller, db_path);
       }},
      {"training.executors",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ListExecutors(caller, db_path);
       }},
      {"training.runtime.read",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ReadRuntime(caller, db_path);
       }},
      {"training.plans",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ListPlans(caller, db_path);
       }},
      {"training.drafts",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json&) {
         return training.ListDrafts(caller, db_path);
       }},
      {"training.draft.read",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json&) {
         return training.ReadDraft(caller, db_path, request.Argument("id"));
       }},
      {"training.draft.estimate",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json&) {
         return training.EstimateDraft(caller, db_path, request.Argument("id"));
       }},
      {"training.run.notifications.read",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json&) {
         return training.ReadRunNotifications(caller, db_path, request.Argument("id"));
       }},
      {"training.run.snapshot",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json&) {
         return training.ReadRunSnapshot(caller, db_path, request.Argument("id"));
       }},
      {"training.results",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json&) {
         return training.ReadRunResults(caller, db_path, request.Argument("id"));
       }},
  };
  static const RouteActions<Action> writes{
      {"training.runtime.update",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json& body) {
         return training.UpdateRuntime(caller, db_path, body);
       }},
      {"training.executor.register",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.RegisterExecutor(caller, db_path, request.Argument("id"), body);
       }},
      {"training.plan.create",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.CreatePlanDraft(caller, db_path, request.Argument("type"), body);
       }},
      {"training.draft.create",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json& body) {
         return training.CreateDraft(caller, db_path, body);
       }},
      {"training.draft.update",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.UpdateDraft(caller, db_path, request.Argument("id"), body);
       }},
      {"training.validate",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.ValidateDraft(caller, db_path, request.Argument("id"), body);
       }},
      {"training.start",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.StartDraft(caller, db_path, request.Argument("id"), body);
       }},
      {"training.runs.compare",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest&,
          const nlohmann::json& body) {
         return training.CompareRuns(caller, db_path, body);
       }},
      {"training.run.notifications.update",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.UpdateRunNotifications(caller, db_path, request.Argument("id"), body);
       }},
      {"training.recover",
       [](const TrainingService& training, const AuthCredentials& caller,
          const std::string& db_path, const RoutedRequest& request,
          const nlohmann::json& body) {
         return training.RecoverBlock(caller, db_path, request.Argument("id"),
                                      request.Argument("action_id"), body);
       }},
  };
  if (!reads.HasPath(request) && !writes.HasPath(request)) {
    return std::nullopt;
  }
  const auto caller = AuthRequestCredentials::From(request.http());
  if (const auto* read = reads.Find(request)) {
    return TrainingHttpReply::Of((*read)(training_, caller, db_path, request, {}));
  }
  const auto* write = writes.Find(request);
  if (write == nullptr) {
    return RefuseMethod(db_path, request);
  }
  nlohmann::json body;
  if (const auto rejected = ParseBody(request.http(), body)) {
    return RejectItem(db_path, request, *rejected);
  }
  return TrainingHttpReply::Of((*write)(training_, caller, db_path, request, body));
}

HttpResponse TrainingWorkflowHttpService::RefuseMethod(const std::string& db_path,
                                                       const RoutedRequest& request) const {
  // The paths with an answer of their own to a wrong method.
  static const RouteActions<std::pair<int, const char*>> refusals{
      {"training.artifacts", {404, kRunNotFound}},
      {"training.blocks", {404, kRunNotFound}},
      {"training.resources", {404, kRunNotFound}},
      {"training.plans", {404, kRunNotFound}},
      {"training.plan.create", {404, kRunNotFound}},
      {"training.runs.compare", {404, kRunNotFound}},
      {"training.runtime.read", {405, "Use GET or PUT for the Training runtime."}},
      {"training.executors", {405, "Use PUT to register an executor version."}},
      {"training.executor.register", {405, "Use PUT to register an executor version."}},
  };
  if (const auto* refusal = refusals.FindPath(request)) {
    return TrainingHttpReply::Message(refusal->first, refusal->second);
  }
  return RejectItem(db_path, request, TrainingHttpReply::Message(405, kMethodNotAllowed));
}

HttpResponse TrainingWorkflowHttpService::RejectItem(const std::string& db_path,
                                                     const RoutedRequest& request,
                                                     const HttpResponse& response) const {
  static const RouteActions<bool> drafts{
      {"training.draft.update", true},
      {"training.draft.estimate", true},
      {"training.validate", true},
      {"training.start", true},
  };
  static const RouteActions<bool> runs{
      {"training.run.notifications.update", true},
      {"training.run.snapshot", true},
      {"training.results", true},
      {"training.recover", true},
  };
  const HttpRequest& http = request.http();
  if (drafts.HasPath(request)) {
    const auto draft = training_.FindDraft(AuthRequestCredentials::From(http), db_path,
                                           TrainingHttpAccess::Need(http), request.Argument("id"));
    return draft.outcome == ServiceOutcome::Ok ? response : TrainingHttpReply::Of(draft);
  }
  if (runs.HasPath(request)) {
    const auto run = FindRun(db_path, http, request.Argument("id"));
    return run.outcome == ServiceOutcome::Ok ? response : TrainingHttpReply::Of(run);
  }
  return response;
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

std::optional<HttpResponse> TrainingWorkflowHttpService::ParseBody(const HttpRequest& request,
                                                                   nlohmann::json& body) {
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
    return std::nullopt;
  } catch (const std::exception& error) {
    return TrainingHttpReply::Message(422, error.what());
  }
}

}  // namespace naim::controller
