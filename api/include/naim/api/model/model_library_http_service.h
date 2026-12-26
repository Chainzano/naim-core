#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/api/model/model_library_http_support.h"
#include "naim/control/model/hugging_face_hub.h"
#include "naim/control/model/model_library_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class ModelLibraryHttpService {
 public:
  explicit ModelLibraryHttpService(
      ModelLibraryHttpSupport support,
      naim::controller::HuggingFaceHub hub = naim::controller::HuggingFaceHub());

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const naim::controller::RoutedRequest& request) const;

 private:
  using Action = HttpResponse (ModelLibraryHttpService::*)(const std::string& db_path,
                                                           const HttpRequest& request) const;

  HttpResponse List(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse Export(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse BundleManifest(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse BundleChunk(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse Update(const std::string& db_path, const HttpRequest& request) const;
  // The model of the body field "model_id" or "path", else of the query field
  // "path".
  HttpResponse Delete(const std::string& db_path, const HttpRequest& request) const;
  // The receipt of a model deletion: body fields plan_id and run_id.
  HttpResponse DeletionStatus(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse HuggingFaceStatus(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse SaveHuggingFaceToken(const std::string& db_path, const HttpRequest& request) const;
  // The public facts and the files of a repository, before a download.
  HttpResponse Inspect(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse Download(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse Quantize(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse Jobs(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse StopJob(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse ResumeJob(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse HideJob(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse DeleteJob(const std::string& db_path, const HttpRequest& request) const;

  HttpResponse BuildResultResponse(const naim::controller::ServiceResult& result) const;
  // The job of a job operation: the "job_id" body field, else the query.
  static std::optional<std::string> JobId(const HttpRequest& request);

  ModelLibraryHttpSupport support_;
  naim::controller::HuggingFaceHub hub_;
};

}  // namespace naim::controller
