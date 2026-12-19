#include "training_route_test_client.h"

#include <stdexcept>
#include <utility>

#include "default_settings.h"
#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

TrainingRouteTestClient::TrainingRouteTestClient(TrainingService& training)
    : training_(training) {}

std::optional<HttpResponse> TrainingRouteTestClient::Send(const std::string& db_path,
                                                          const std::string& artifacts_root,
                                                          HttpRequest request) const {
  request.headers["cookie"] = "naim.sid=" + AdministratorSession(db_path);
  return TrainingHttpRouteHandler(training_, naim::test::kDefaultSettings).TryHandle(
      db_path, artifacts_root, RoutedRequest(request));
}

std::string TrainingRouteTestClient::AdministratorSession(const std::string& db_path) {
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

}  // namespace naim::controller
