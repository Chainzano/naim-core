#include "naim/api/model/model_library_http_service.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "naim/api/http/route_actions.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/http/http_message_support.h"

using nlohmann::json;

ModelLibraryHttpService::ModelLibraryHttpService(ModelLibraryHttpSupport support)
    : support_(std::move(support)) {}

HttpResponse ModelLibraryHttpService::BuildResultResponse(
    const naim::controller::ServiceResult& result) const {
  return support_.build_json_response(
      naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload, {});
}

json ModelLibraryHttpService::ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return json::object();
  }
  return json::parse(request.body);
}

std::string ModelLibraryHttpService::EntryPath(const HttpRequest& request) {
  const json body = ParseJsonBody(request);
  if (body.contains("path") && body.at("path").is_string()) {
    return body.at("path").get<std::string>();
  }
  return naim::controller::HttpMessageSupport::FindQueryString(request, "path")
      .value_or(std::string{});
}

std::optional<std::string> ModelLibraryHttpService::JobId(const HttpRequest& request) {
  const json body = ParseJsonBody(request);
  if (body.contains("job_id") && body.at("job_id").is_string()) {
    const auto value = ModelLibraryService::Trim(body.at("job_id").get<std::string>());
    if (!value.empty()) {
      return value;
    }
  }
  if (const auto query =
          naim::controller::HttpMessageSupport::FindQueryString(request, "job_id");
      query.has_value()) {
    const auto value = ModelLibraryService::Trim(*query);
    if (!value.empty()) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<HttpResponse> ModelLibraryHttpService::HandleRequest(
    const std::string& db_path,
    const naim::controller::RoutedRequest& request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"models.list", &ModelLibraryHttpService::List},
      {"models.update", &ModelLibraryHttpService::Update},
      {"models.delete", &ModelLibraryHttpService::Delete},
      {"models.huggingface.status", &ModelLibraryHttpService::HuggingFaceStatus},
      {"models.huggingface.save", &ModelLibraryHttpService::SaveHuggingFaceToken},
      {"models.download", &ModelLibraryHttpService::Download},
      {"models.quantize", &ModelLibraryHttpService::Quantize},
      {"models.jobs", &ModelLibraryHttpService::Jobs},
      {"models.jobs.stop", &ModelLibraryHttpService::StopJob},
      {"models.jobs.resume", &ModelLibraryHttpService::ResumeJob},
      {"models.jobs.hide", &ModelLibraryHttpService::HideJob},
      {"models.jobs.delete", &ModelLibraryHttpService::DeleteJob},
  };
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return actions.HasPath(request)
               ? std::optional(support_.build_json_response(
                     405, json{{"status", "method_not_allowed"}}, {}))
               : std::nullopt;
  }
  try {
    return (this->**action)(db_path, request.http());
  } catch (const std::exception& error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.http().path}},
                                        {});
  }
}

HttpResponse ModelLibraryHttpService::List(const std::string& db_path,
                                           const HttpRequest&) const {
  return support_.build_json_response(
      200, support_.model_library_service().BuildPayload(db_path), {});
}

HttpResponse ModelLibraryHttpService::Update(const std::string& db_path,
                                             const HttpRequest& request) const {
  json body;
  try {
    body = ParseJsonBody(request);
  } catch (const std::exception& error) {
    return support_.build_json_response(422, json{{"message", error.what()}}, {});
  }
  return BuildResultResponse(support_.model_library_service().UpdateMetadata(db_path, body));
}

HttpResponse ModelLibraryHttpService::Delete(const std::string& db_path,
                                             const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().DeleteEntryByPath(db_path, EntryPath(request)));
}

HttpResponse ModelLibraryHttpService::HuggingFaceStatus(const std::string&,
                                                        const HttpRequest&) const {
  try {
    return support_.build_json_response(
        200, support_.model_library_service().BuildHuggingFaceAuthPayload(), {});
  } catch (const std::exception&) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", "Hugging Face authentication is unavailable"}},
        {});
  }
}

HttpResponse ModelLibraryHttpService::SaveHuggingFaceToken(const std::string&,
                                                           const HttpRequest& request) const {
  try {
    return BuildResultResponse(
        support_.model_library_service().SetHuggingFaceAuth(ParseJsonBody(request)));
  } catch (const std::exception&) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", "Hugging Face authentication is unavailable"}},
        {});
  }
}

HttpResponse ModelLibraryHttpService::Download(const std::string& db_path,
                                               const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().EnqueueDownload(db_path, ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Quantize(const std::string& db_path,
                                               const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().EnqueueQuantization(db_path, ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Jobs(const std::string& db_path,
                                           const HttpRequest&) const {
  return support_.build_json_response(
      200, support_.model_library_service().BuildJobsPayload(db_path), {});
}

HttpResponse ModelLibraryHttpService::StopJob(const std::string& db_path,
                                              const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().StopDownloadJob(db_path, JobId(request)));
}

HttpResponse ModelLibraryHttpService::ResumeJob(const std::string& db_path,
                                                const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().ResumeDownloadJob(db_path, JobId(request)));
}

HttpResponse ModelLibraryHttpService::HideJob(const std::string& db_path,
                                              const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().HideDownloadJob(db_path, JobId(request)));
}

HttpResponse ModelLibraryHttpService::DeleteJob(const std::string& db_path,
                                                const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().DeleteDownloadJob(db_path, JobId(request)));
}
