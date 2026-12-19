#pragma once

#include <optional>
#include <string>

#include <nlohmann/json_fwd.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/settings/control_settings.h"
#include "naim/control/training/training_run_storage_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the workspaces and the extra artifacts of a Training run:
// /runs/{id}/storage/{action} and /runs/{id}/cleanup/{action}. It calls
// TrainingRunStorageService.
class TrainingRunStorageHttpService final {
 public:
  explicit TrainingRunStorageHttpService(const TrainingSettings& settings)
      : settings_(settings) {}

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  using Operation = ServiceResult (*)(const TrainingRunStorageService& storage,
                                      const AuthCredentials& caller,
                                      const std::string& run_id,
                                      const nlohmann::json& body);

  // The error of the run access when the caller cannot use the run, else the
  // given response.
  static HttpResponse Reject(const TrainingRunStorageService& storage,
                             const HttpRequest& request,
                             const std::string& run_id,
                             int status_code,
                             const std::string& message);

  const TrainingSettings& settings_;
};

}  // namespace naim::controller
