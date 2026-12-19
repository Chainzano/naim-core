#include "naim/api/model/model_library_http_service.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/model/model_entry_deletion.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

using nlohmann::json;

ModelLibraryHttpService::ModelLibraryHttpService(ModelLibraryHttpSupport support,
                                                 naim::controller::HuggingFaceHub hub)
    : support_(std::move(support)), hub_(std::move(hub)) {}

HttpResponse ModelLibraryHttpService::BuildResultResponse(
    const naim::controller::ServiceResult& result) const {
  return support_.build_json_response(
      naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload, {});
}

std::optional<std::string> ModelLibraryHttpService::JobId(const HttpRequest& request) {
  const json body = HttpMessageSupport::ParseJsonBody(request);
  if (body.contains("job_id") && body.at("job_id").is_string()) {
    const auto value = ModelLibraryService::Trim(body.at("job_id").get<std::string>());
    if (!value.empty()) {
      return value;
    }
  }
  if (const auto query =
          HttpMessageSupport::FindQueryString(request, "job_id");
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
      {"models.inspect", &ModelLibraryHttpService::Inspect},
      {"models.download", &ModelLibraryHttpService::Download},
      {"models.quantize", &ModelLibraryHttpService::Quantize},
      {"models.deletion.status", &ModelLibraryHttpService::DeletionStatus},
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
    return HttpMessageSupport::BuildFailureResponse(request.http(), error);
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
    body = HttpMessageSupport::ParseJsonBody(request);
  } catch (const std::exception& error) {
    return support_.build_json_response(422, json{{"message", error.what()}}, {});
  }
  return BuildResultResponse(support_.model_library_service().UpdateMetadata(db_path, body));
}

HttpResponse ModelLibraryHttpService::Delete(const std::string& db_path,
                                             const HttpRequest& request) const {
  const json body = HttpMessageSupport::ParseJsonBody(request);
  std::string model_id;
  if (HttpMessageSupport::FindQueryString(request, "model_id")) {
    return support_.build_json_response(
        400, json{{"status", "bad_request"}, {"message", "model_id must be in the body"}}, {});
  }
  if (body.contains("model_id")) {
    // An empty id must not become a deletion by path: it can name another model.
    if (body.at("model_id").is_string()) {
      model_id = body.at("model_id").get<std::string>();
    }
    if (model_id.empty() || (body.contains("path") && !body.at("path").is_string())) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "model_id must be a string with text, and path must be a string"}},
          {});
    }
  }
  const auto path = body.contains("path") && body.at("path").is_string()
                        ? body.at("path").get<std::string>()
                        : HttpMessageSupport::FindQueryString(request, "path").value_or("");
  return BuildResultResponse(
      naim::controller::ModelEntryDeletion(support_.model_library_service(), db_path)
          .Delete(naim::controller::AuthRequestCredentials::From(request), model_id, path));
}

HttpResponse ModelLibraryHttpService::DeletionStatus(const std::string& db_path,
                                                     const HttpRequest& request) const {
  naim::ControllerStore store(db_path);
  const auto caller = naim::controller::AuthRequestCredentials::From(request);
  const auto user =
      AuthSupportService().AuthenticateControllerUserSession(store, caller);
  if (!user.has_value()) {
    // A deletion belongs to a person. A service account has none.
    return support_.build_json_response(
        404, json{{"message", "Cleanup plan not found."}}, {});
  }
  std::string plan_id;
  std::string run_id;
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    plan_id = body.at("plan_id").get<std::string>();
    run_id = body.at("run_id").get<std::string>();
  } catch (const json::exception&) {
    return support_.build_json_response(
        422, json{{"message", "The body needs the fields plan_id and run_id."}}, {});
  }
  try {
    return support_.build_json_response(
        200,
        naim::controller::TrainingArtifactCleanup(store).ReadOwned(
            plan_id, run_id, user->first.id,
            caller.mcp_identity ? caller.mcp_identity->key_id : std::string{}),
        {});
  } catch (const std::out_of_range& error) {
    return support_.build_json_response(404, json{{"message", error.what()}}, {});
  } catch (const std::invalid_argument& error) {
    // The report of a node does not agree with the plan.
    return support_.build_json_response(422, json{{"message", error.what()}}, {});
  }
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
  const json body = HttpMessageSupport::ParseJsonBody(request);
  try {
    return BuildResultResponse(support_.model_library_service().SetHuggingFaceAuth(body));
  } catch (const std::exception&) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", "Hugging Face authentication is unavailable"}},
        {});
  }
}

HttpResponse ModelLibraryHttpService::Inspect(const std::string&,
                                              const HttpRequest& request) const {
  return BuildResultResponse(hub_.Inspect(HttpMessageSupport::ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Download(const std::string& db_path,
                                               const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().EnqueueDownload(
          db_path, HttpMessageSupport::ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Quantize(const std::string& db_path,
                                               const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().EnqueueQuantization(
          db_path, HttpMessageSupport::ParseJsonBody(request)));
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

}  // namespace naim::controller
