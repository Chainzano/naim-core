#pragma once

#include <optional>
#include <string>

#include "naim/control/training/training_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Sends a request to the Training HTTP routes as the administrator of the
// database. The tests of the Training routes use it. The first call makes the
// bootstrap administrator when the database has no user.
class TrainingRouteTestClient final {
 public:
  explicit TrainingRouteTestClient(TrainingService& training);

  std::optional<HttpResponse> Send(const std::string& db_path,
                                   const std::string& artifacts_root,
                                   HttpRequest request) const;

 private:
  static std::string AdministratorSession(const std::string& db_path);

  TrainingService& training_;
};

}  // namespace naim::controller
