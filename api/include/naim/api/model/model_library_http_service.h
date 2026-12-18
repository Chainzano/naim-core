#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/model/model_library_http_support.h"
#include "naim/control/model/model_library_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

class ModelLibraryHttpService {
 public:
  explicit ModelLibraryHttpService(ModelLibraryHttpSupport support);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const HttpRequest& request) const;

 private:
  HttpResponse BuildResultResponse(const naim::controller::ServiceResult& result) const;
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  // The entry path of a delete: the "path" body field, else the query.
  static std::string EntryPath(const HttpRequest& request);
  // The job of a job operation: the "job_id" body field, else the query.
  static std::optional<std::string> JobId(const HttpRequest& request);

  ModelLibraryHttpSupport support_;
};
