#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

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
                                        const HttpRequest& request) const;

 private:
  std::optional<HttpResponse> HandleCatalog(const std::string& db_path,
                                            const HttpRequest& request,
                                            const std::string& suffix) const;
  std::optional<HttpResponse> HandlePlans(const std::string& db_path,
                                          const HttpRequest& request,
                                          const std::string& suffix) const;
  std::optional<HttpResponse> HandleDrafts(const std::string& db_path,
                                           const HttpRequest& request,
                                           const std::string& suffix) const;
  HttpResponse HandleDraft(const std::string& db_path,
                           const HttpRequest& request,
                           const std::string& id,
                           const std::string& action) const;
  std::optional<HttpResponse> HandleRuns(const std::string& db_path,
                                         const HttpRequest& request,
                                         const std::string& suffix) const;
  // The check of TrainingService::FindRun with the message of these routes.
  ServiceResult FindRun(const std::string& db_path,
                        const HttpRequest& request,
                        const std::string& id) const;
  HttpResponse HandleRun(const std::string& db_path,
                         const HttpRequest& request,
                         const std::string& id,
                         const std::string& action) const;
  // The JSON body, or the error response when the body is not valid JSON.
  static std::optional<HttpResponse> ParseBody(const HttpRequest& request, nlohmann::json& body);
  // The error of the item read when the read fails, else the given response.
  static HttpResponse Reject(const ServiceResult& read, const HttpResponse& response);

  const TrainingService& training_;
};

}  // namespace naim::controller
