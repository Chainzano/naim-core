#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/control/training/training_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training workflow: the runtime, the executors, the
// artifacts, the plans, the drafts, and the results and the recovery of a run.
// It calls the workflow operations of TrainingService.
class TrainingWorkflowHttpService final {
 public:
  explicit TrainingWorkflowHttpService(const TrainingService& training);

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  // The answer to a method that the path does not have.
  HttpResponse RefuseMethod(const std::string& db_path, const RoutedRequest& request) const;
  // The error of the draft or run read when the read fails, else the given response.
  HttpResponse RejectItem(const std::string& db_path,
                          const RoutedRequest& request,
                          const HttpResponse& response) const;
  // The check of TrainingService::FindRun with the message of these routes.
  ServiceResult FindRun(const std::string& db_path,
                        const HttpRequest& request,
                        const std::string& id) const;
  // The JSON body, or the error response when the body is not valid JSON.
  static std::optional<HttpResponse> ParseBody(const HttpRequest& request, nlohmann::json& body);

  const TrainingService& training_;
};

}  // namespace naim::controller
