#include "model/model_library_http_service.h"

#include <stdexcept>
#include <utility>

using nlohmann::json;

ModelLibraryHttpService::ModelLibraryHttpService(ModelLibraryHttpSupport support)
    : support_(std::move(support)) {}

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
    if (request.method == "PATCH") return support_.model_library_service().UpdateMetadata(db_path, request);
    if (request.method == "DELETE") {
      try {
        return support_.model_library_service().DeleteEntryByPath(db_path, request);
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
        return support_.model_library_service().SetHuggingFaceAuth(request);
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
      return support_.model_library_service().EnqueueDownload(db_path, request);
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
      return support_.model_library_service().EnqueueQuantization(db_path, request);
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/model-library/skills-factory-worker") {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return support_.model_library_service().SetSkillsFactoryWorker(db_path, request);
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
      return support_.model_library_service().StopDownloadJob(db_path, request);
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
      return support_.model_library_service().ResumeDownloadJob(db_path, request);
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
      return support_.model_library_service().HideDownloadJob(db_path, request);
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
      return support_.model_library_service().DeleteDownloadJob(db_path, request);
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
