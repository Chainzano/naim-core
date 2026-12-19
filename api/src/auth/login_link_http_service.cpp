#include "naim/api/auth/login_link_http_service.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>

#include "naim/api/http/route_actions.h"
#include "naim/control/infra/service_outcome_code.h"

namespace naim::controller {

using nlohmann::json;

LoginLinkHttpService::LoginLinkHttpService(const AuthHttpSupport &support)
    : support_(support) {}

std::optional<HttpResponse>
LoginLinkHttpService::RestrictLinkSession(const std::string &db_path,
                                          const naim::controller::RoutedRequest &request) const {
  // One name for each path. true: the session cannot read the path either.
  static const naim::controller::RouteList<bool> credential_paths{
      {"access.login-links.list", true},
      {"access.login-links.revoke", true},
      {"access.ssh-keys.list", false},
      {"access.ssh-keys.delete", false},
      {"access.users.read", false},
      {"access.users.list", false},
      {"access.users.sessions", false},
      {"access.users.sessions.revoke", false},
      {"access.users.passkeys", false},
      {"access.users.passkeys.delete", false},
      {"access.users.recover", false},
      {"access.invites.list", false},
      {"access.invites.revoke", false},
      {"keys.access.list", false},
      {"keys.access.rotate", false},
      {"keys.access.revoke", false},
      {"keys.grants.list", false},
      {"keys.grants.revoke", false},
      {"keys.grants.audit", false},
      {"installer.grant.exchange", false},
      {"installer.grant.acknowledge", false},
      {"access.connections.list", false},
      {"access.connections.update", false},
      {"access.connections.log", false},
      {"planes.service-tokens.issue", true},
      {"keys.conversations.read", true},
      {"training.operators.grant", true},
      {"nodes.release.rollout", true},
      {"planes.render.compose", true},
      {"planes.render.inference", true},
      {"training.links.list", false},
      {"training.links.identity", false},
      {"training.links.revoke", false},
      {"training.links.check", false},
  };
  const bool read = request.http().method == "GET" || request.http().method == "HEAD";
  const auto *closed = credential_paths.FindPath(request);
  const bool restricted = closed != nullptr && (*closed || !read);
  if (!restricted) {
    return std::nullopt;
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session =
      support_.authenticate_controller_user_session(store, request.http());
  if (!session.has_value() || session->second.login_link_id <= 0) {
    return std::nullopt;
  }
  return Respond(403, {{"status", "login_link_session_restricted"},
                       {"message", "A login link session cannot manage users, sign-in "
                                   "methods, keys, tokens, training operators, "
                                   "controller links, service conversations or "
                                   "releases, or read the files of a plane."}});
}

std::optional<HttpResponse>
LoginLinkHttpService::HandleRequest(const std::string &db_path,
                                    const naim::controller::RoutedRequest &routed) const {
  static const naim::controller::RouteActions<Action> actions{
      {"sign-in.login-link", &LoginLinkHttpService::HandleRedeem},
      {"access.login-links.list", &LoginLinkHttpService::HandleCollection},
      {"access.login-links.create", &LoginLinkHttpService::HandleCollection},
  };
  static const naim::controller::RouteActions<bool> item{{"access.login-links.revoke", true}};
  const auto *action = actions.FindPath(routed);
  if (action == nullptr && !item.HasPath(routed)) {
    return std::nullopt;
  }
  const HttpRequest &request = routed.http();
  try {
    if (!support_.IsSameOriginRequest(request)) {
      return Respond(403, {{"status", "same_origin_json_required"},
                           {"message", "send JSON from the controller origin"}});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (action != nullptr) {
      return (this->**action)(store, request);
    }
    return HandleRevoke(store, request, routed.Argument("id"));
  } catch (const json::exception &error) {
    return Respond(400, {{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::invalid_argument &error) {
    return Respond(400, {{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::exception &error) {
    return Respond(500, {{"status", "internal_error"}, {"message", error.what()}});
  }
}

HttpResponse
LoginLinkHttpService::HandleCollection(naim::ControllerStore &store,
                                       const HttpRequest &request) const {
  const auto session = support_.authenticate_controller_user_session(store, request);
  if (auto refused = RefuseNonOwnerSession(session, request.method == "GET")) {
    return *refused;
  }
  const int user_id = session->first.id;
  LoginLinks links = Links(store);
  if (request.method == "GET") {
    return Respond(200, {{"items", links.List(user_id)}});
  }
  if (request.method != "POST") {
    return Respond(405, {{"status", "method_not_allowed"}});
  }
  return Answer(links.Create(request.body.empty() ? json::object() : json::parse(request.body),
                             {user_id, support_.ResolveRequestRemoteAddress(request)}));
}

HttpResponse LoginLinkHttpService::HandleRevoke(naim::ControllerStore &store,
                                                const HttpRequest &request,
                                                const std::string &item) const {
  const auto session = support_.authenticate_controller_user_session(store, request);
  if (auto refused = RefuseNonOwnerSession(session, false)) {
    return *refused;
  }
  if (item.empty() || item.size() > 9 ||
      !std::all_of(item.begin(), item.end(),
                   [](unsigned char value) { return std::isdigit(value) != 0; })) {
    return Respond(404, {{"status", "not_found"}, {"message", "login link not found"}});
  }
  if (request.method != "DELETE") {
    return Respond(405, {{"status", "method_not_allowed"}});
  }
  return Answer(Links(store).Revoke(
      std::stoi(item), {session->first.id, support_.ResolveRequestRemoteAddress(request)}));
}

HttpResponse LoginLinkHttpService::HandleRedeem(naim::ControllerStore &store,
                                                const HttpRequest &request) const {
  if (request.method != "POST") {
    return Respond(405, {{"status", "method_not_allowed"}});
  }
  const std::string address = support_.ResolveRequestRemoteAddress(request);
  LoginLinks links = Links(store);
  if (!links.Accepts(address)) {
    return support_.build_json_response(
        429,
        {{"status", "too_many_attempts"},
         {"message", "too many failed login link attempts; try again later"}},
        {{"Cache-Control", "no-store"},
         {"Retry-After",
          std::to_string(naim::controller::kLoginLinkFailureWindowSeconds)}});
  }
  const json body = request.body.empty() ? json::object() : json::parse(request.body);
  const std::string token = body.is_object() && body.contains("token") &&
                                    body.at("token").is_string()
                                ? body.at("token").get<std::string>()
                                : "";
  const auto login = links.Open(token, {address, HeaderValue(request, "user-agent")});
  if (!login.has_value()) {
    return Answer(login.error());
  }
  return support_.build_json_response(
      200, login->payload,
      {{"Cache-Control", "no-store"},
       {"Set-Cookie", support_.session_cookie_header(login->session_token, request)}});
}

LoginLinks LoginLinkHttpService::Links(naim::ControllerStore &store) const {
  return {store, support_.auth_support().LoginLinkLimiter()};
}

HttpResponse
LoginLinkHttpService::Answer(const naim::controller::ServiceResult &result) const {
  return Respond(naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload);
}

HttpResponse LoginLinkHttpService::Respond(int status, const json &payload) const {
  return support_.build_json_response(status, payload, {{"Cache-Control", "no-store"}});
}

std::optional<HttpResponse> LoginLinkHttpService::RefuseNonOwnerSession(
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
        &session,
    bool read) const {
  if (!session.has_value()) {
    return Respond(401, {{"status", "unauthorized"},
                         {"message", "authentication required"}});
  }
  // Only the owner, signed in with a passkey, changes the login links. The owner
  // also reads them with naim-cli.
  const bool console_read = read && session->second.session_kind == "cli";
  if (!console_read && (session->second.session_kind != "web" ||
                        session->second.login_link_id > 0)) {
    return Respond(403, {{"status", "passkey_session_required"},
                         {"message", "sign in with a passkey to manage login links"}});
  }
  return std::nullopt;
}

std::string LoginLinkHttpService::HeaderValue(const HttpRequest &request,
                                              const std::string &key) {
  const auto found = request.headers.find(key);
  return found == request.headers.end() ? "" : found->second;
}

}  // namespace naim::controller
