#include "naim/api/auth/login_link_http_service.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <stdexcept>
#include <utility>

#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"

using nlohmann::json;

namespace {

constexpr std::string_view kLoginLinksPath = "/api/v1/auth/login-links";
constexpr std::string_view kRedeemPath = "/api/v1/auth/login-links/redeem";
constexpr std::string_view kTokenPrefix = "naim_ll_";
constexpr std::size_t kTokenHexSize = 64;
constexpr std::size_t kMaxLabelSize = 80;
constexpr std::size_t kMaxUserAgentSize = 256;

// A login link session cannot change anything under these routes.
constexpr std::string_view kCredentialRoutes[] = {
    "/api/v1/auth/ssh-keys",           "/api/v1/auth/users",
    "/api/v1/auth/invites",            "/api/v1/auth/service-accounts",
    "/api/v1/auth/installation-grants", "/api/v1/user-storage",
};

}  // namespace

LoginLinkHttpService::LoginLinkHttpService(const AuthHttpSupport &support)
    : support_(support) {}

json LoginLinkHttpService::SessionPayload(const naim::UserRecord &user,
                                          const naim::AuthSessionRecord &session) {
  if (session.login_link_id <= 0) {
    return nullptr;
  }
  return json{{"link_id", session.login_link_id},
              {"owner", user.username},
              {"expires_at", ApiTime(session.expires_at)}};
}

std::optional<HttpResponse>
LoginLinkHttpService::RestrictLinkSession(const std::string &db_path,
                                          const HttpRequest &request) const {
  const bool read = request.method == "GET" || request.method == "HEAD";
  bool restricted = PathIsOrUnder(request.path, kLoginLinksPath) &&
                    request.path != kRedeemPath;
  for (const auto route : kCredentialRoutes) {
    restricted = restricted || (!read && PathIsOrUnder(request.path, route));
  }
  if (!restricted) {
    return std::nullopt;
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session = support_.authenticate_controller_user_session(store, request);
  if (!session.has_value() || session->second.login_link_id <= 0) {
    return std::nullopt;
  }
  return Respond(403, {{"status", "login_link_session_restricted"},
                       {"message", "A login link session cannot manage login links, "
                                   "access keys, passkeys, SSH keys or users."}});
}

std::optional<HttpResponse>
LoginLinkHttpService::HandleRequest(const std::string &db_path,
                                    const HttpRequest &request) const {
  if (!PathIsOrUnder(request.path, kLoginLinksPath)) {
    return std::nullopt;
  }
  try {
    if (!IsSameOriginRequest(request)) {
      return Respond(403, {{"status", "same_origin_json_required"},
                           {"message", "send JSON from the controller origin"}});
    }
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (request.path == kRedeemPath) {
      return HandleRedeem(store, request);
    }
    if (request.path == kLoginLinksPath) {
      return HandleCollection(store, request);
    }
    return HandleRevoke(store, request,
                        request.path.substr(kLoginLinksPath.size() + 1));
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
  if (auto refused = RefuseNonOwnerSession(session)) {
    return *refused;
  }
  const auto &user = session->first;
  if (request.method == "GET") {
    const auto sessions = store.LoadActiveAuthSessionsForUser(user.id);
    json items = json::array();
    for (const auto &link : store.LoadLoginLinksForUser(user.id)) {
      const auto active = std::count_if(
          sessions.begin(), sessions.end(), [&](const naim::AuthSessionRecord &item) {
            return item.login_link_id == link.id;
          });
      items.push_back(LinkPayload(link, static_cast<int>(active)));
    }
    return Respond(200, {{"items", std::move(items)}});
  }
  if (request.method != "POST") {
    return Respond(405, {{"status", "method_not_allowed"}});
  }
  const json body = request.body.empty() ? json::object() : json::parse(request.body);
  if (!body.is_object()) {
    throw std::invalid_argument("the request body must be a JSON object");
  }
  const int hours = IntegerField(body, "hours", naim::controller::kLoginLinkDefaultHours,
                                 naim::controller::kLoginLinkMinHours,
                                 naim::controller::kLoginLinkMaxHours);
  const int max_uses =
      IntegerField(body, "max_uses", 1, 1, naim::controller::kLoginLinkMaxUses);
  const std::string token = NewToken();
  naim::LoginLinkRecord record;
  record.user_id = user.id;
  record.token_hash = naim::ComputeSha256Hex(token);
  record.label = LabelField(body);
  record.expires_at = support_.sql_timestamp_after_seconds(hours * 60 * 60);
  record.max_uses = max_uses;
  const auto link = store.InsertLoginLink(record);
  Audit(store, "login_link.create", "success", user.id, link.id,
        support_.ResolveRequestRemoteAddress(request),
        {{"hours", hours}, {"max_uses", max_uses}});
  // The token is in the fragment: browsers do not send it to the server, to
  // proxies or in the Referer header.
  return Respond(201, {{"link", LinkPayload(link, 0)},
                       {"token", token},
                       {"login_url", support_.resolve_webauthn_origin(request) +
                                         support_.build_public_path("/login-link") +
                                         "#" + token},
                       {"token_visible_once", true}});
}

HttpResponse LoginLinkHttpService::HandleRevoke(naim::ControllerStore &store,
                                                const HttpRequest &request,
                                                const std::string &item) const {
  const auto session = support_.authenticate_controller_user_session(store, request);
  if (auto refused = RefuseNonOwnerSession(session)) {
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
  const int link_id = std::stoi(item);
  const auto revoked = store.RevokeLoginLink(session->first.id, link_id,
                                             support_.utc_now_sql_timestamp());
  if (!revoked.has_value()) {
    return Respond(404, {{"status", "not_found"}, {"message", "login link not found"}});
  }
  Audit(store, "login_link.revoke", "success", session->first.id, link_id,
        support_.ResolveRequestRemoteAddress(request),
        {{"sessions_revoked", *revoked}});
  return Respond(200, {{"revoked", true}, {"sessions_revoked", *revoked}});
}

HttpResponse LoginLinkHttpService::HandleRedeem(naim::ControllerStore &store,
                                                const HttpRequest &request) const {
  if (request.method != "POST") {
    return Respond(405, {{"status", "method_not_allowed"}});
  }
  const std::string address = support_.ResolveRequestRemoteAddress(request);
  auto &limiter = support_.LoginLinkLimiter();
  if (limiter.Blocked(address)) {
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
  const std::string user_agent =
      HeaderValue(request, "user-agent").substr(0, kMaxUserAgentSize);
  // The audit keeps the reason, never the token.
  const auto fail = [&](const std::string &reason, int link_id) {
    limiter.RecordFailure(address);
    Audit(store, "login_link.use", "failure", 0, link_id, address,
          {{"reason", reason}, {"user_agent", user_agent}});
    return Respond(403, {{"status", "login_link_invalid"},
                         {"message", "The login link is expired, revoked, used up "
                                     "or not valid."}});
  };
  if (!IsWellFormedToken(token)) {
    return fail("malformed_token", 0);
  }
  const std::string now = support_.utc_now_sql_timestamp();
  const auto link = store.UseLoginLink(naim::ComputeSha256Hex(token), now, address);
  if (!link.has_value()) {
    return fail("unknown_expired_revoked_or_used_up", 0);
  }
  const auto owner = store.LoadUserById(link->user_id);
  if (!owner.has_value() || owner->disabled) {
    return fail("user_disabled", link->id);
  }
  // The session ends together with the link.
  const std::string session_token = naim::RandomTokenBase64(32);
  naim::AuthSessionRecord session;
  session.token_hash = naim::ComputeSha256Hex(session_token);
  session.user_id = owner->id;
  session.session_kind = "web";
  session.expires_at = link->expires_at;
  session.last_used_at = now;
  session.login_link_id = link->id;
  store.InsertAuthSession(session);
  Audit(store, "login_link.use", "success", owner->id, link->id, address,
        {{"user_agent", user_agent},
         {"use_count", link->use_count},
         {"max_uses", link->max_uses}});
  return support_.build_json_response(
      200,
      {{"user", support_.build_user_payload(*owner)},
       {"login_link", SessionPayload(*owner, session)}},
      {{"Cache-Control", "no-store"},
       {"Set-Cookie", support_.session_cookie_header(session_token, request)}});
}

HttpResponse LoginLinkHttpService::Respond(int status, const json &payload) const {
  return support_.build_json_response(status, payload, {{"Cache-Control", "no-store"}});
}

std::optional<HttpResponse> LoginLinkHttpService::RefuseNonOwnerSession(
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
        &session) const {
  if (!session.has_value()) {
    return Respond(401, {{"status", "unauthorized"},
                         {"message", "authentication required"}});
  }
  // Only the owner, signed in with a passkey, manages the login links.
  if (session->second.session_kind != "web" || session->second.login_link_id > 0) {
    return Respond(403, {{"status", "passkey_session_required"},
                         {"message", "sign in with a passkey to manage login links"}});
  }
  return std::nullopt;
}

bool LoginLinkHttpService::IsSameOriginRequest(const HttpRequest &request) const {
  const auto origin = request.headers.find("origin");
  if (origin != request.headers.end() &&
      origin->second != support_.ResolveWebAuthnOrigin(request)) {
    return false;
  }
  return request.method != "POST" ||
         HeaderValue(request, "content-type").starts_with("application/json");
}

std::string LoginLinkHttpService::LabelField(const json &body) const {
  if (!body.contains("label") || body.at("label").is_null()) {
    return "";
  }
  if (!body.at("label").is_string()) {
    throw std::invalid_argument("label must be a string");
  }
  const auto label = support_.Trim(body.at("label").get<std::string>());
  if (label.size() > kMaxLabelSize ||
      std::any_of(label.begin(), label.end(),
                  [](unsigned char item) { return std::iscntrl(item) != 0; })) {
    throw std::invalid_argument(
        "label must have at most 80 characters and no control characters");
  }
  return label;
}

bool LoginLinkHttpService::PathIsOrUnder(const std::string &path,
                                         std::string_view root) {
  return path == root || (path.size() > root.size() && path.starts_with(root) &&
                          path[root.size()] == '/');
}

std::string LoginLinkHttpService::ApiTime(const std::string &value) {
  return naim::controller::ControllerTimeSupport::FormatApiUtcTimestamp(value);
}

json LoginLinkHttpService::NullableApiTime(const std::string &value) {
  return value.empty() ? json(nullptr) : json(ApiTime(value));
}

std::string LoginLinkHttpService::HeaderValue(const HttpRequest &request,
                                              const std::string &key) {
  const auto found = request.headers.find(key);
  return found == request.headers.end() ? "" : found->second;
}

std::string LoginLinkHttpService::NewToken() {
  // 256 random bits as 64 hex characters, after a prefix that names the kind.
  return std::string(kTokenPrefix) +
         naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
}

bool LoginLinkHttpService::IsWellFormedToken(const std::string &token) {
  return token.size() == kTokenPrefix.size() + kTokenHexSize &&
         token.starts_with(kTokenPrefix) &&
         std::all_of(token.begin() + static_cast<std::ptrdiff_t>(kTokenPrefix.size()),
                     token.end(), [](unsigned char item) {
                       return std::isdigit(item) != 0 || (item >= 'a' && item <= 'f');
                     });
}

int LoginLinkHttpService::IntegerField(const json &body, const char *key, int fallback,
                                       int min_value, int max_value) {
  if (!body.contains(key) || body.at(key).is_null()) {
    return fallback;
  }
  if (!body.at(key).is_number_integer()) {
    throw std::invalid_argument(std::string(key) + " must be an integer");
  }
  const auto value = body.at(key).get<long long>();
  if (value < min_value || value > max_value) {
    throw std::invalid_argument(std::string(key) + " must be from " +
                                std::to_string(min_value) + " to " +
                                std::to_string(max_value));
  }
  return static_cast<int>(value);
}

json LoginLinkHttpService::LinkPayload(const naim::LoginLinkRecord &link,
                                       int active_sessions) {
  return json{
      {"id", link.id},
      {"label", link.label},
      {"created_at", ApiTime(link.created_at)},
      {"expires_at", ApiTime(link.expires_at)},
      {"max_uses", link.max_uses},
      {"use_count", link.use_count},
      {"uses_left", std::max(0, link.max_uses - link.use_count)},
      {"last_used_at", NullableApiTime(link.last_used_at)},
      {"last_used_ip",
       link.last_used_ip.empty() ? json(nullptr) : json(link.last_used_ip)},
      {"active_session_count", active_sessions},
      {"status", link.use_count >= link.max_uses ? "used_up" : "active"},
  };
}

void LoginLinkHttpService::Audit(naim::ControllerStore &store,
                                 const std::string &event_type,
                                 const std::string &outcome, int actor_user_id,
                                 int link_id, const std::string &address,
                                 const json &detail) {
  store.InsertAuthAuditEvent(
      {0, event_type, outcome, actor_user_id,
       link_id > 0 ? "login-link:" + std::to_string(link_id) : "", address,
       detail.dump(), ""});
}
