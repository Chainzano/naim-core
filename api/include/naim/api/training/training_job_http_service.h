#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/control/training/training_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training jobs and datasets: presets, preflight,
// dataset inspection and preparation, jobs and their progress. It calls the
// job operations of TrainingService.
class TrainingJobHttpService final {
 public:
  explicit TrainingJobHttpService(const TrainingService& training);

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const std::string& artifacts_root,
                                        const RoutedRequest& request) const;

 private:
  // The operations before a job: presets, preflight, datasets, inspections, and
  // the list of jobs.
  std::optional<HttpResponse> HandlePreparation(const std::string& db_path,
                                                const std::string& artifacts_root,
                                                const RoutedRequest& request) const;
  std::optional<HttpResponse> HandleJob(const std::string& db_path,
                                        const RoutedRequest& request) const;
  // The JSON body, or the error response when the body is not valid JSON.
  static std::optional<HttpResponse> ParseBody(const HttpRequest& request,
                                               int error_status,
                                               const std::string& error_status_text,
                                               nlohmann::json& body);

  const TrainingService& training_;
};

}  // namespace naim::controller
