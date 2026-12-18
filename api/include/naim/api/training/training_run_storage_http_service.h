#pragma once

#include <optional>
#include <string>

#include "naim/control/training/training_run_storage_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the workspaces and the extra artifacts of a Training run:
// /runs/{id}/storage/{action} and /runs/{id}/cleanup/{action}. It calls
// TrainingRunStorageService.
class TrainingRunStorageHttpService final {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const HttpRequest& request) const;

 private:
  static HttpResponse HandleStorage(const TrainingRunStorageService& storage,
                                    const HttpRequest& request,
                                    const std::string& run_id,
                                    const std::string& action);
  static HttpResponse HandleCleanup(const TrainingRunStorageService& storage,
                                    const HttpRequest& request,
                                    const std::string& run_id,
                                    const std::string& action);
  // The error of the run access when the caller cannot use the run, else the
  // given response.
  static HttpResponse Reject(const TrainingRunStorageService& storage,
                             const HttpRequest& request,
                             const std::string& run_id,
                             int status_code,
                             const std::string& message);
};

}  // namespace naim::controller
