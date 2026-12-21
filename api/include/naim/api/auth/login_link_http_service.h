#pragma once

#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/auth/login_links.h"
#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// A user who signs in with a passkey or SSH key can manage personal login links.
class LoginLinkHttpService final {
 public:
  explicit LoginLinkHttpService(const AuthHttpSupport &support);

  // Handles /api/v1/auth/login-links and its sub-paths.
  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const naim::controller::RoutedRequest &request) const;

  // Returns a 403 answer when a login link session changes credentials, keys,
  // users, training operators or controller links, or starts a release, or reads
  // login links, the conversations of a service account or the rendered files of
  // a plane. Otherwise returns nothing.
  std::optional<HttpResponse> RestrictLinkSession(
      const std::string &db_path, const naim::controller::RoutedRequest &request) const;

 private:
  using Action = HttpResponse (LoginLinkHttpService::*)(naim::ControllerStore &store,
                                                        const HttpRequest &request) const;

  HttpResponse HandleCollection(naim::ControllerStore &store,
                                const HttpRequest &request) const;
  HttpResponse HandleRevoke(naim::ControllerStore &store,
                            const HttpRequest &request,
                            const std::string &item) const;
  HttpResponse HandleRedeem(naim::ControllerStore &store,
                            const HttpRequest &request) const;
  HttpResponse Respond(int status, const nlohmann::json &payload) const;
  std::optional<HttpResponse> RefuseNonOwnerSession(
      const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
          &session) const;
  naim::controller::LoginLinks Links(naim::ControllerStore &store) const;
  HttpResponse Answer(const naim::controller::ServiceResult &result) const;

  static std::string HeaderValue(const HttpRequest &request, const std::string &key);

  const AuthHttpSupport &support_;
};

}  // namespace naim::controller
