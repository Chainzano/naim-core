#pragma once

#include <optional>
#include <stdexcept>
#include <string>

#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/control/training/training_service.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/sqlite_store.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

// Sends a request to the Training HTTP routes as the administrator of the
// database. The tests of the Training routes use it. The first call makes the
// bootstrap administrator when the database has no user.
class TrainingRouteTestClient final {
 public:
  explicit TrainingRouteTestClient(TrainingService& training) : training_(training) {}

  std::optional<HttpResponse> Send(const std::string& db_path,
                                   const std::string& artifacts_root,
                                   HttpRequest request) const {
    const std::string token = AdministratorSession(db_path);
    request.headers["cookie"] = "naim.sid=" + token;
    return TrainingHttpRouteHandler(training_).TryHandle(db_path, artifacts_root, request);
  }

 private:
  static std::string AdministratorSession(const std::string& db_path) {
    naim::ControllerStore store(db_path);
    std::optional<naim::UserRecord> administrator;
    const auto users = store.LoadUsers();
    for (const auto& user : users) {
      if (user.role == "admin" && !user.disabled) {
        administrator = user;
        break;
      }
    }
    if (!administrator) {
      if (!users.empty()) {
        throw std::runtime_error("The test database has users but no administrator.");
      }
      administrator = store.CreateBootstrapAdmin("operator");
    }
    const std::string token = "training-route-test-" + std::to_string(administrator->id);
    const std::string token_hash = naim::ComputeSha256Hex(token);
    if (!store.LoadActiveAuthSession(token_hash).has_value()) {
      naim::AuthSessionRecord session;
      session.token_hash = token_hash;
      session.user_id = administrator->id;
      session.session_kind = "web";
      session.expires_at = "2099-01-01 00:00:00";
      store.InsertAuthSession(session);
    }
    return token;
  }

  TrainingService& training_;
};

}  // namespace naim::controller
