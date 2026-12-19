#pragma once

#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/sqlite_store.h"

namespace naim::controller {

inline constexpr int kLoginLinkMinHours = 1;
inline constexpr int kLoginLinkMaxHours = 168;
inline constexpr int kLoginLinkDefaultHours = 24;
inline constexpr int kLoginLinkMaxUses = 100;

}  // namespace naim::controller

// Login links. A user with a passkey browser session makes a link to the own
// account. A person who opens the link gets a browser session of that account
// without a passkey. The session ends no later than the link. Revoking the
// link ends its sessions. A link session cannot use the routes of
// RestrictLinkSession.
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

  // The login link part of /api/v1/auth/state, or null for other sessions.
  static nlohmann::json SessionPayload(const naim::UserRecord &user,
                                       const naim::AuthSessionRecord &session);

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
  // The passkey session of the owner, or the answer that refuses the call.
  std::optional<HttpResponse> RefuseNonOwnerSession(
      const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
          &session) const;
  std::string LabelField(const nlohmann::json &body) const;

  static std::string ApiTime(const std::string &value);
  static nlohmann::json NullableApiTime(const std::string &value);
  static std::string HeaderValue(const HttpRequest &request, const std::string &key);
  static std::string NewToken();
  static bool IsWellFormedToken(const std::string &token);
  static int IntegerField(const nlohmann::json &body, const char *key, int fallback,
                          int min_value, int max_value);
  static nlohmann::json LinkPayload(const naim::LoginLinkRecord &link,
                                    int active_sessions);
  static void Audit(naim::ControllerStore &store, const std::string &event_type,
                    const std::string &outcome, int actor_user_id, int link_id,
                    const std::string &address, const nlohmann::json &detail);

  const AuthHttpSupport &support_;
};
