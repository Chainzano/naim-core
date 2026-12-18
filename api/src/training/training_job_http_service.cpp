#include "naim/api/training/training_job_http_service.h"

#include <exception>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_caller.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

namespace {

constexpr char kRoot[] = "/api/v1/training/";
constexpr char kJobsPrefix[] = "/api/v1/training/jobs/";
constexpr char kInspectionPrefix[] = "/api/v1/training/inspections/";

}  // namespace

TrainingJobHttpService::TrainingJobHttpService(const TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingJobHttpService::TryHandle(
    const std::string& db_path,
    const std::string& artifacts_root,
    const HttpRequest& request) const {
  const std::string root = kRoot;
  const auto method_not_allowed = [] {
    return TrainingHttpReply::Payload(405, {{"status", "method_not_allowed"}});
  };
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(request));
  nlohmann::json body;
  if (request.path == root + "presets") {
    return request.method == "GET" ? TrainingHttpReply::Of(training_.ListPresets(caller, db_path))
                                   : method_not_allowed();
  }
  if (request.path == root + "preflight") {
    if (request.method != "POST") {
      return method_not_allowed();
    }
    if (auto rejected = ParseBody(request, 400, "bad_request", body)) {
      return rejected;
    }
    return TrainingHttpReply::Of(training_.PreflightJob(caller, db_path, artifacts_root, body));
  }
  if (request.path == root + "datasets/inspect") {
    if (request.method != "POST") {
      return method_not_allowed();
    }
    if (auto rejected = ParseBody(request, 400, "bad_request", body)) {
      return rejected;
    }
    return TrainingHttpReply::Of(training_.InspectDataset(caller, db_path, body));
  }
  if (request.path == root + "datasets/prepare") {
    if (request.method != "POST") {
      return method_not_allowed();
    }
    if (auto rejected = ParseBody(request, 400, "bad_request", body)) {
      return rejected;
    }
    return TrainingHttpReply::Of(
        training_.PrepareDatasetRequest(caller, db_path, artifacts_root, body));
  }
  if (request.path == root + "jobs") {
    if (request.method == "GET") {
      return TrainingHttpReply::Of(training_.ListJobs(caller, db_path, request.query_params));
    }
    if (request.method != "POST") {
      return method_not_allowed();
    }
    if (auto rejected = ParseBody(request, 500, "internal_error", body)) {
      return rejected;
    }
    return TrainingHttpReply::Of(training_.CreateJob(caller, db_path, artifacts_root, body));
  }
  if (request.method == "GET" && request.path.starts_with(kInspectionPrefix)) {
    return TrainingHttpReply::Of(training_.ReadInspection(
        caller, db_path, request.path.substr(std::string(kInspectionPrefix).size())));
  }
  return HandleJob(db_path, request);
}

std::optional<HttpResponse> TrainingJobHttpService::HandleJob(const std::string& db_path,
                                                              const HttpRequest& request) const {
  const std::string prefix = kJobsPrefix;
  if (!request.path.starts_with(prefix) || request.path.size() <= prefix.size()) {
    return std::nullopt;
  }
  const auto remainder = request.path.substr(prefix.size());
  const auto slash = remainder.find('/');
  const auto job_id = remainder.substr(0, slash);
  const auto action = slash == std::string::npos ? std::string{} : remainder.substr(slash + 1);
  if (request.method != "GET") {
    if (auto rejected = TrainingService::RejectControllerCheckChange(job_id)) {
      return TrainingHttpReply::Of(*rejected);
    }
  }
  const auto caller = TrainingCaller::Request(AuthRequestCredentials::From(request));
  if (action.empty()) {
    if (request.method == "GET") {
      return TrainingHttpReply::Of(training_.GetJob(caller, db_path, job_id));
    }
    if (request.method == "DELETE") {
      return TrainingHttpReply::Of(training_.DeleteJob(caller, db_path, job_id));
    }
    return TrainingHttpReply::Payload(405, {{"status", "method_not_allowed"}});
  }
  if (request.method == "POST" && action == "stop") {
    return TrainingHttpReply::Of(
        training_.UpdateJobStatus(caller, db_path, job_id, "stopping", "stopping"));
  }
  if (request.method == "POST" && action == "resume") {
    return TrainingHttpReply::Of(
        training_.UpdateJobStatus(caller, db_path, job_id, "queued", "queued"));
  }
  if (request.method == "POST" && action == "hide") {
    return TrainingHttpReply::Of(training_.HideJob(caller, db_path, job_id));
  }
  if (request.method == "GET" && (action == "metrics" || action == "logs" || action == "events")) {
    const std::string kind = action == "metrics" ? "metric" : action == "logs" ? "log" : "event";
    return TrainingHttpReply::Of(
        training_.ReadProgress(caller, db_path, job_id, kind, request.query_params));
  }
  return TrainingHttpReply::Payload(404, {{"status", "not_found"}, {"path", request.path}});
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
