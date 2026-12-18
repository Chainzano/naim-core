#include "naim/api/auth/user_admin_http_service.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string_view>
#include <vector>

#include "naim/control/auth/registration_invites.h"
#include "naim/security/crypto_utils.h"

using nlohmann::json;

namespace {

constexpr std::string_view kUsersPath = "/api/v1/auth/users";

json NullableText(const std::string &value) {
  return value.empty() ? json(nullptr) : json(value);
}

json SessionPayload(const naim::AuthSessionRecord &session) {
  // The session id is the stored token hash. It cannot authenticate.
  return json{{"id", session.token_hash},
              {"session_kind", session.session_kind},
              {"plane_name", NullableText(session.plane_name)},
              {"created_at", session.created_at},
              {"expires_at", session.expires_at},
              {"last_used_at", NullableText(session.last_used_at)}};
}

json PasskeyPayload(const naim::WebAuthnCredentialRecord &credential) {
  auto transports = json::parse(credential.transports_json, nullptr, false);
  if (!transports.is_array()) {
    transports = json::array();
  }
  return json{{"id", credential.id},
              {"credential_id", credential.credential_id},
              {"transports", std::move(transports)},
              {"created_at", credential.created_at},
              {"last_used_at", NullableText(credential.last_used_at)}};
}

std::optional<int> ParseId(const std::string &value) {
  if (value.empty() || value.size() > 9 ||
      !std::all_of(value.begin(), value.end(),
                   [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
    return std::nullopt;
  }
  return std::stoi(value);
}

std::vector<std::string> SplitPath(const std::string &value) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (start <= value.size()) {
    const auto slash = value.find('/', start);
    const auto end = slash == std::string::npos ? value.size() : slash;
    parts.push_back(value.substr(start, end - start));
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  return parts;
}

}  // namespace

UserAdminHttpService::UserAdminHttpService(const AuthHttpSupport &support)
    : support_(support) {}

std::optional<HttpResponse>
UserAdminHttpService::HandleRequest(const std::string &db_path,
                                    const HttpRequest &request) const {
  const std::string &path = request.path;
  if (path != kUsersPath && !path.starts_with(std::string(kUsersPath) + "/")) {
    return std::nullopt;
  }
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
    if (session->second.session_kind != "web" ||
        session->first.role != "admin") {
      return respond(403, {{"status", "forbidden"},
                           {"message", "administrator browser session required"}});
    }
    const int actor_id = session->first.id;
    const auto audit = [&](const std::string &event_type, int target_user_id,
                           json detail = json::object()) {
      detail["target_user_id"] = target_user_id;
      store.InsertAuthAuditEvent({0, event_type, "success", actor_id, "",
                                  request.remote_address, detail.dump(), ""});
    };
    const auto user_payload = [&](const naim::UserRecord &user) {
      return json{
          {"id", user.id},
          {"username", user.username},
          {"role", user.role},
          {"disabled", user.disabled},
          {"created_at", user.created_at},
          {"updated_at", user.updated_at},
          {"last_login_at", NullableText(user.last_login_at)},
          {"passkey_count", store.LoadWebAuthnCredentialsForUser(user.id).size()},
          {"active_session_count",
           store.LoadActiveAuthSessionsForUser(user.id).size()}};
    };

    if (path == kUsersPath) {
      if (request.method != "GET") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      json items = json::array();
      for (const auto &user : store.LoadUsers()) {
        items.push_back(user_payload(user));
      }
      return respond(200, {{"items", std::move(items)}});
    }

    const auto parts = SplitPath(path.substr(kUsersPath.size() + 1));
    const auto user_id = ParseId(parts.front());
    const auto user = user_id.has_value() ? store.LoadUserById(*user_id)
                                          : std::nullopt;
    if (!user.has_value()) {
      return respond(404, {{"status", "not_found"}, {"message", "user not found"}});
    }
    const std::string resource = parts.size() > 1 ? parts.at(1) : "";
    const std::string item = parts.size() > 2 ? parts.at(2) : "";
    if (parts.size() > 3 || (parts.size() == 3 && item.empty())) {
      return respond(404, {{"status", "not_found"}});
    }
    const std::string now = support_.utc_now_sql_timestamp();

    if (resource.empty()) {
      if (request.method == "GET") {
        return respond(200, {{"user", user_payload(*user)}});
      }
      if (request.method != "PATCH") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      const json body = request.body.empty() ? json::object()
                                             : json::parse(request.body);
      static const std::set<std::string> kRoles{"admin", "training_operator",
                                                "user"};
      std::string role = user->role;
      bool disabled = user->disabled;
      if (!body.is_object() || (!body.contains("role") && !body.contains("disabled"))) {
        return respond(400, {{"status", "bad_request"},
                             {"message", "role or disabled is required"}});
      }
      if (body.contains("role")) {
        if (!body.at("role").is_string() ||
            !kRoles.contains(body.at("role").get<std::string>())) {
          return respond(400, {{"status", "invalid_role"},
                               {"message", "role must be admin, training_operator or user"}});
        }
        role = body.at("role").get<std::string>();
      }
      if (body.contains("disabled")) {
        if (!body.at("disabled").is_boolean()) {
          return respond(400, {{"status", "bad_request"},
                               {"message", "disabled must be a boolean"}});
        }
        disabled = body.at("disabled").get<bool>();
      }
      const auto result = store.UpdateUserAccess(user->id, role, disabled, now);
      if (result == naim::UserAccessUpdateResult::kLastAdministrator) {
        return respond(409, {{"status", "last_administrator"},
                             {"message", "at least one active administrator is required"}});
      }
      if (result == naim::UserAccessUpdateResult::kNotFound) {
        return respond(404, {{"status", "not_found"}, {"message", "user not found"}});
      }
      audit("user.access.update", user->id,
            {{"previous_role", user->role}, {"role", role},
             {"previous_disabled", user->disabled}, {"disabled", disabled}});
      return respond(200, {{"user", user_payload(*store.LoadUserById(user->id))}});
    }

    if (resource == "sessions") {
      if (item.empty() && request.method == "GET") {
        json items = json::array();
        for (const auto &active : store.LoadActiveAuthSessionsForUser(user->id)) {
          items.push_back(SessionPayload(active));
        }
        return respond(200, {{"items", std::move(items)}});
      }
      if (request.method != "DELETE") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      if (item.empty()) {
        const int revoked = store.RevokeAuthSessionsForUser(user->id, now);
        audit("user.sessions.revoke", user->id, {{"revoked", revoked}});
        return respond(200, {{"revoked", revoked}});
      }
      const auto target = store.LoadActiveAuthSession(item);
      if (!target.has_value() || target->user_id != user->id ||
          !store.RevokeAuthSession(item, now)) {
        return respond(404, {{"status", "not_found"}, {"message", "session not found"}});
      }
      audit("user.sessions.revoke", user->id, {{"revoked", 1}});
      return respond(200, {{"revoked", 1}});
    }

    if (resource == "passkeys") {
      if (item.empty() && request.method == "GET") {
        json items = json::array();
        for (const auto &credential :
             store.LoadWebAuthnCredentialsForUser(user->id)) {
          items.push_back(PasskeyPayload(credential));
        }
        return respond(200, {{"items", std::move(items)}});
      }
      if (item.empty() || request.method != "DELETE") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      const auto passkey_id = ParseId(item);
      if (!passkey_id.has_value() ||
          !store.DeleteWebAuthnCredential(user->id, *passkey_id)) {
        return respond(404, {{"status", "not_found"}, {"message", "passkey not found"}});
      }
      audit("user.passkey.delete", user->id, {{"passkey_id", *passkey_id}});
      return respond(200, {{"deleted", true}});
    }

    if (resource == "recovery-invite" && item.empty()) {
      if (request.method != "POST") {
        return respond(405, {{"status", "method_not_allowed"}});
      }
      if (user->disabled) {
        return respond(409, {{"status", "user_disabled"},
                             {"message", "enable the user before account recovery"}});
      }
      const std::string token = naim::controller::NewRegistrationInviteToken();
      const auto invite = store.CreateRegistrationInvite(
          actor_id, naim::ComputeSha256Hex(token),
          support_.sql_timestamp_after_seconds(
              naim::controller::kRegistrationInviteLifetimeSeconds),
          user->id);
      audit("user.recovery_invite.create", user->id, {{"invite_id", invite.id}});
      json payload = support_.build_invite_payload(invite);
      payload["token"] = token;
      payload["registration_url"] = support_.build_registration_url(request, token);
      return respond(200, {{"invite", std::move(payload)},
                           {"token_visible_once", true}});
    }
    return respond(404, {{"status", "not_found"}});
  } catch (const json::exception &error) {
    return respond(400, {{"status", "bad_request"}, {"message", error.what()}});
  } catch (const std::exception &error) {
    return respond(500, {{"status", "internal_error"}, {"message", error.what()}});
  }
}
