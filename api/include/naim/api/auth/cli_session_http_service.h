#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/sqlite_store.h"

// Sessions of naim-cli. A user signs a message of the controller with one of
// the own SSH keys and gets a session with the rights of the user. The session
// cannot change credentials: see Restrict.
class CliSessionHttpService final {
 public:
  explicit CliSessionHttpService(const AuthHttpSupport& support);

  // nullopt: the route is not for the sign-in of naim-cli.
  std::optional<HttpResponse> HandleRequest(const std::string& db_path,
                                            const naim::controller::RoutedRequest& routed) const;
  // The answer 403 when a session of naim-cli changes SSH keys, invites,
  // access keys, installation grants, secured connections or the links to other
  // controllers. The other routes that give access take only a browser session.
  std::optional<HttpResponse> Restrict(const std::string& db_path,
                                       const naim::controller::RoutedRequest& routed) const;

 private:
  using Action = HttpResponse (CliSessionHttpService::*)(naim::ControllerStore& store,
                                                         const HttpRequest& request) const;

  HttpResponse Challenge(naim::ControllerStore& store, const HttpRequest& request) const;
  HttpResponse Verify(naim::ControllerStore& store, const HttpRequest& request) const;
  HttpResponse Respond(int status, const nlohmann::json& payload) const;
  HttpResponse Refuse(int status, const std::string& code, const std::string& message) const;
  void Audit(naim::ControllerStore& store, const HttpRequest& request, int user_id,
             const std::string& outcome, const std::string& fingerprint) const;

  const AuthHttpSupport& support_;
};
