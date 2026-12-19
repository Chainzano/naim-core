#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/control/training/training_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training runs. It calls the run operations of
// TrainingService. The workflow routes under /runs/ must be tried first.
class TrainingRunHttpService final {
 public:
  explicit TrainingRunHttpService(const TrainingService& training);

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  std::optional<HttpResponse> HandleRun(const std::string& db_path,
                                        const RoutedRequest& request) const;
  // The error of a run request that no operation can take: the error of the run
  // read when the caller cannot read the run, else the given response.
  HttpResponse RejectRun(const std::string& db_path,
                         const HttpRequest& request,
                         const std::string& id,
                         int status_code,
                         const std::string& message) const;

  const TrainingService& training_;
};

}  // namespace naim::controller
