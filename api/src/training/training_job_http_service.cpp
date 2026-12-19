#include "naim/api/training/training_job_http_service.h"

#include <exception>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_caller.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

TrainingJobHttpService::TrainingJobHttpService(const TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingJobHttpService::TryHandle(
    const std::string& db_path,
    const std::string& artifacts_root,
    const RoutedRequest& request) const {
  if (auto response = HandlePreparation(db_path, artifacts_root, request)) {
    return response;
  }
  return HandleJob(db_path, request);
}

std::optional<HttpResponse> TrainingJobHttpService::HandlePreparation(
    const std::string& db_path,
    const std::string& artifacts_root,
    const RoutedRequest& request) const {
  using Read = ServiceResult (*)(const TrainingService& training,
                                 const TrainingCaller& caller,
                                 const std::string& db_path,
                                 const RoutedRequest& request);
  using Post = ServiceResult (*)(const TrainingService& training,
                                 const TrainingCaller& caller,
                                 const std::string& db_path,
                                 const std::string& artifacts_root,
                                 const nlohmann::json& body);
  static const RouteActions<Read> reads{
      {"training.presets",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest&) {
         return training.ListPresets(caller, db_path);
       }},
      {"training.jobs.list",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.ListJobs(caller, db_path, request.http().query_params);
       }},
      {"training.inspection.read",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.ReadInspection(caller, db_path, request.Argument("id"));
       }},
  };
  static const RouteActions<Post> posts{
      {"training.preflight",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const std::string& artifacts_root,
          const nlohmann::json& body) {
         return training.PreflightJob(caller, db_path, artifacts_root, body);
       }},
      {"training.datasets.inspect",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const std::string&,
          const nlohmann::json& body) {
         return training.InspectDataset(caller, db_path, body);
       }},
      {"training.datasets.prepare",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const std::string& artifacts_root,
          const nlohmann::json& body) {
         return training.PrepareDatasetRequest(caller, db_path, artifacts_root, body);
       }},
  };
  static const RouteActions<bool> create_job{{"training.jobs.create", true}};
  static const RouteActions<bool> inspection{{"training.inspection.read", true}};
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(request.http()));
  if (const auto* read = reads.Find(request)) {
    return TrainingHttpReply::Of((*read)(training_, caller, db_path, request));
  }
  nlohmann::json body;
  if (const auto* post = posts.Find(request)) {
    if (auto rejected = ParseBody(request.http(), 400, "bad_request", body)) {
      return rejected;
    }
    return TrainingHttpReply::Of((*post)(training_, caller, db_path, artifacts_root, body));
  }
  if (create_job.Find(request) != nullptr) {
    if (auto rejected = ParseBody(request.http(), 500, "internal_error", body)) {
      return rejected;
    }
    return TrainingHttpReply::Of(training_.CreateJob(caller, db_path, artifacts_root, body));
  }
  // An inspection has the common 404 of the router for a wrong method.
  if (inspection.HasPath(request) || (!reads.HasPath(request) && !posts.HasPath(request))) {
    return std::nullopt;
  }
  return TrainingHttpReply::Payload(405, {{"status", "method_not_allowed"}});
}

std::optional<HttpResponse> TrainingJobHttpService::HandleJob(const std::string& db_path,
                                                              const RoutedRequest& request) const {
  using Action = ServiceResult (*)(const TrainingService& training,
                                   const TrainingCaller& caller,
                                   const std::string& db_path,
                                   const RoutedRequest& request);
  static const RouteActions<Action> actions{
      {"training.jobs.read",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.GetJob(caller, db_path, request.Argument("id"));
       }},
      {"training.jobs.delete",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.DeleteJob(caller, db_path, request.Argument("id"));
       }},
      {"training.jobs.stop",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.UpdateJobStatus(caller, db_path, request.Argument("id"), "stopping",
                                         "stopping");
       }},
      {"training.jobs.resume",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.UpdateJobStatus(caller, db_path, request.Argument("id"), "queued",
                                         "queued");
       }},
      {"training.jobs.hide",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.HideJob(caller, db_path, request.Argument("id"));
       }},
      {"training.metrics",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.ReadProgress(caller, db_path, request.Argument("id"), "metric",
                                      request.http().query_params);
       }},
      {"training.logs",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.ReadProgress(caller, db_path, request.Argument("id"), "log",
                                      request.http().query_params);
       }},
      {"training.events",
       [](const TrainingService& training, const TrainingCaller& caller,
          const std::string& db_path, const RoutedRequest& request) {
         return training.ReadProgress(caller, db_path, request.Argument("id"), "event",
                                      request.http().query_params);
       }},
  };
  static const RouteActions<bool> job{{"training.jobs.read", true}};
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  if (request.http().method != "GET") {
    if (auto rejected = TrainingService::RejectControllerCheckChange(request.Argument("id"))) {
      return TrainingHttpReply::Of(*rejected);
    }
  }
  if (const auto* action = actions.Find(request)) {
    return TrainingHttpReply::Of(
        (*action)(training_,
                  TrainingCaller::Request(AuthRequestCredentials::From(request.http())),
                  db_path, request));
  }
  return job.HasPath(request)
             ? TrainingHttpReply::Payload(405, {{"status", "method_not_allowed"}})
             : TrainingHttpReply::Payload(
                   404, {{"status", "not_found"}, {"path", request.http().path}});
}

std::optional<HttpResponse> TrainingJobHttpService::ParseBody(const HttpRequest& request,
                                                              int error_status,
                                                              const std::string& error_status_text,
                                                              nlohmann::json& body) {
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
    return std::nullopt;
  } catch (const std::exception& error) {
    return TrainingHttpReply::Payload(
        error_status, {{"status", error_status_text}, {"message", error.what()}});
  }
}

}  // namespace naim::controller
