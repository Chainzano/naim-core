#include "naim/api/model/model_library_http_service.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/service_outcome_code.h"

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
  return naim::controller::composition_support::FindQueryString(request, "path")
      .value_or(std::string{});
}

std::optional<std::string> ModelLibraryHttpService::JobId(const HttpRequest& request) {
  const auto trim = [](const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
      return std::string{};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
  };
  const json body = ParseJsonBody(request);
  if (body.contains("job_id") && body.at("job_id").is_string()) {
    const auto value = trim(body.at("job_id").get<std::string>());
    if (!value.empty()) {
      return value;
    }
  }
  if (const auto query =
          naim::controller::composition_support::FindQueryString(request, "job_id");
      query.has_value()) {
    const auto value = trim(*query);
    if (!value.empty()) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<HttpResponse> ModelLibraryHttpService::HandleRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.path == "/api/v1/model-library") {
    if (request.method == "GET") {
      try {
        return support_.build_json_response(
            200, support_.model_library_service().BuildPayload(db_path), {});
      } catch (const std::exception& error) {
        return support_.build_json_response(
            500,
            json{{"status", "internal_error"},
                 {"message", error.what()},
                 {"path", request.path}},
            {});
      }
    }
    if (request.method == "PATCH") {
      json body;
      try {
        body = ParseJsonBody(request);
      } catch (const std::exception& error) {
        return support_.build_json_response(422, json{{"message", error.what()}}, {});
      }
      return BuildResultResponse(support_.model_library_service().UpdateMetadata(db_path, body));
    }
    if (request.method == "DELETE") {
      try {
        return BuildResultResponse(
            support_.model_library_service().DeleteEntryByPath(db_path, EntryPath(request)));
      } catch (const std::exception& error) {
        return support_.build_json_response(
            500,
            json{{"status", "internal_error"},
                 {"message", error.what()},
                 {"path", request.path}},
            {});
      }
    }
    return support_.build_json_response(
        405, json{{"status", "method_not_allowed"}}, {});
  }

  if (request.path == "/api/v1/model-library/huggingface-auth") {
    try {
      if (request.method == "GET") {
        return support_.build_json_response(
            200, support_.model_library_service().BuildHuggingFaceAuthPayload(), {});
      }
      if (request.method == "POST") {
        return BuildResultResponse(
            support_.model_library_service().SetHuggingFaceAuth(ParseJsonBody(request)));
      }
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    } catch (const std::exception&) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", "Hugging Face authentication is unavailable"}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/download") {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return BuildResultResponse(
          support_.model_library_service().EnqueueDownload(db_path, ParseJsonBody(request)));
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/quantize") {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return BuildResultResponse(
          support_.model_library_service().EnqueueQuantization(db_path, ParseJsonBody(request)));
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/jobs/stop") {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return BuildResultResponse(
          support_.model_library_service().StopDownloadJob(db_path, JobId(request)));
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/jobs/resume") {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return BuildResultResponse(
          support_.model_library_service().ResumeDownloadJob(db_path, JobId(request)));
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/jobs/hide") {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return BuildResultResponse(
          support_.model_library_service().HideDownloadJob(db_path, JobId(request)));
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/jobs") {
    if (request.method == "GET") {
      try {
        return support_.build_json_response(
            200, support_.model_library_service().BuildJobsPayload(db_path), {});
      } catch (const std::exception& error) {
        return support_.build_json_response(
            500,
            json{{"status", "internal_error"},
                 {"message", error.what()},
                 {"path", request.path}},
            {});
      }
    }
    if (request.method != "DELETE") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return BuildResultResponse(
          support_.model_library_service().DeleteDownloadJob(db_path, JobId(request)));
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  return std::nullopt;
}
