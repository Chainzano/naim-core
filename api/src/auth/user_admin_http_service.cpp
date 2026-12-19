#include "naim/api/auth/user_admin_http_service.h"

#include <algorithm>
#include <cctype>

#include "naim/api/http/route_actions.h"
#include "naim/control/auth/registration_invites.h"
#include "naim/control/auth/user_accounts.h"
#include "naim/control/infra/service_outcome_code.h"

namespace naim::controller {

using nlohmann::json;

namespace {

std::optional<int> ParseId(const std::string &value) {
  if (value.empty() || value.size() > 9 ||
      !std::all_of(value.begin(), value.end(),
                   [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
    return std::nullopt;
  }
  return std::stoi(value);
}

}  // namespace

UserAdminHttpService::UserAdminHttpService(const AuthHttpSupport &support)
    : support_(support) {}

std::optional<HttpResponse>
UserAdminHttpService::HandleRequest(const std::string &db_path,
                                    const naim::controller::RoutedRequest &routed) const {
  static const naim::controller::RouteActions<Resource> resources{
      {"access.users.list", Resource::kUsers},
      {"access.users.read", Resource::kUser},
      {"access.users.update", Resource::kUser},
      {"access.users.sessions", Resource::kSessions},
      {"access.users.sessions.revoke", Resource::kSessions},
      {"access.users.sessions.revoke-all", Resource::kSessions},
      {"access.users.passkeys", Resource::kPasskeys},
      {"access.users.passkeys.delete", Resource::kPasskeys},
      {"access.users.recover", Resource::kRecovery},
  };
  const auto *resource = resources.FindPath(routed);
  if (resource == nullptr) {
    return std::nullopt;
  }
  const HttpRequest &request = routed.http();
  const auto respond = [&](int status, const json &payload) {
    return support_.build_json_response(status, payload,
                                        {{"Cache-Control", "no-store"}});
  };
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session =
        support_.authenticate_controller_user_session(store, request);
    if (!session.has_value()) {
      return respond(401, {{"status", "unauthorized"},
                           {"message", "authentication required"}});
    }
    if (session->first.role != "admin" ||
        !AcceptsSession(*resource, request, session->second)) {
      return respond(403, {{"status", "forbidden"},
                           {"message", "administrator browser session required"}});
    }
    const auto actor = support_.ActorOf(*session, request);
    naim::controller::UserAccounts accounts(store);
    const auto answer = [&](const naim::controller::ServiceResult &result) {
      return respond(naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload);
    };

    if (*resource == Resource::kUsers) {
      if (request.method != "GET") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      return respond(200, {{"items", accounts.List()}});
    }

    const auto user_id = ParseId(routed.Argument("id"));
    const auto user = user_id.has_value() ? store.LoadUserById(*user_id)
                                          : std::nullopt;
    if (!user.has_value()) {
      return respond(404, {{"status", "not_found"}, {"message", "user not found"}});
    }

    if (*resource == Resource::kUser) {
      if (request.method == "GET") {
        return respond(200, {{"user", accounts.Read(*user)}});
      }
      if (request.method != "PATCH") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      const json body = request.body.empty() ? json::object()
                                             : json::parse(request.body);
      return answer(accounts.ChangeAccess(*user, body, actor));
    }

    if (*resource == Resource::kSessions) {
      const bool has_item = routed.arguments().contains("session_id");
      if (!has_item && request.method == "GET") {
        return respond(200, {{"items", accounts.Sessions(*user)}});
      }
      if (request.method != "DELETE") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      return answer(has_item ? accounts.RevokeSession(*user, routed.Argument("session_id"), actor)
                             : accounts.RevokeSessions(*user, actor));
    }

    if (*resource == Resource::kPasskeys) {
      const bool has_item = routed.arguments().contains("passkey_id");
      if (!has_item && request.method == "GET") {
        return respond(200, {{"items", accounts.Passkeys(*user)}});
      }
      if (!has_item || request.method != "DELETE") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      // No passkey has the ID 0.
      const auto passkey_id = ParseId(routed.Argument("passkey_id")).value_or(0);
      return answer(accounts.DeletePasskey(*user, passkey_id, actor));
    }

    if (request.method != "POST") {
      return respond(405, {{"status", "method_not_allowed"}});
    }
    naim::controller::RegistrationInvites invites(store, support_.links());
    return answer(accounts.InviteToRecover(*user, actor, invites));
  } catch (const json::exception &error) {
    return respond(400, {{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::exception &error) {
    return respond(500, {{"status", "internal_error"}, {"message", error.what()}});
  }
}

bool UserAdminHttpService::AcceptsSession(Resource resource, const HttpRequest &request,
                                          const naim::AuthSessionRecord &session) {
  if (session.session_kind == "web") {
    return true;
  }
  // The ID of a session is the hash of its token, so naim-cli does not get it.
  return session.session_kind == "cli" && request.method == "GET" &&
         resource != Resource::kSessions;
}

}  // namespace naim::controller
