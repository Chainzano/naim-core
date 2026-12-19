#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_http_service.h"
#include "naim/api/auth/auth_http_support.h"
#include "naim/api/auth/login_link_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/operations/route_table.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::controller::AuthHttpService;
using naim::controller::AuthHttpSupport;
using naim::controller::AuthSupportService;

namespace fs = std::filesystem;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct TempDir {
  fs::path path;
  explicit TempDir(const std::string &prefix)
      : path(fs::temp_directory_path() /
             (prefix + "-" +
              naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12))) {
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};

struct Reply {
  int status = 0;
  json body;
  std::map<std::string, std::string> headers;
};

std::string CookieToken(const Reply &reply) {
  const auto cookie = reply.headers.find("Set-Cookie");
  if (cookie == reply.headers.end() || !cookie->second.starts_with("naim.sid=")) {
    return "";
  }
  const auto end = cookie->second.find(';');
  return cookie->second.substr(9, end - 9);
}

struct Fixture {
  TempDir temp{"naim-login-links"};
  std::string db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store{db_path};
  AuthSupportService auth;
  naim::controller::ControlNodeSettings settings;
  AuthHttpService service{AuthHttpSupport(auth, settings)};

  Fixture() { store.Initialize(); }

  Reply Call(const std::string &method, const std::string &path,
             const std::string &session, const json &body = nullptr,
             const std::string &address = "198.51.100.1",
             std::map<std::string, std::string> headers = {}) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    request.remote_address = address;
    request.headers = std::move(headers);
    if (!session.empty()) {
      request.headers["cookie"] = "naim.sid=" + session;
    }
    if (!body.is_null()) {
      request.body = body.dump();
      request.headers.try_emplace("content-type", "application/json");
    }
    request.headers.try_emplace("user-agent", "LoginLinkTest/1.0");
    const auto response = service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
    Expect(response.has_value(), path + " must be handled");
    return Reply{response->status_code, json::parse(response->body, nullptr, false),
                 response->headers};
  }

  Reply Create(const std::string &session, const json &body = json::object()) {
    return Call("POST", "/api/v1/auth/login-links", session, body);
  }

  Reply Redeem(const std::string &token, const std::string &address) {
    return Call("POST", "/api/v1/auth/login-links/redeem", "", {{"token", token}},
                address);
  }
};

void TestCreateRedeemAndRestrictions() {
  Fixture fixture;
  auto &store = fixture.store;
  const auto owner = store.CreateBootstrapAdmin("owner");
  const auto owner_session = fixture.auth.CreateControllerSession(store, owner.id, "web");

  Expect(fixture.Create("").status == 401, "creating a link needs a session");
  Expect(fixture.Create(owner_session, {{"hours", 0}}).status == 400,
         "the lifetime is at least one hour");
  Expect(fixture.Create(owner_session, {{"hours", 169}}).status == 400,
         "the lifetime is at most 168 hours");
  Expect(fixture.Create(owner_session, {{"hours", "24"}}).status == 400,
         "the lifetime must be an integer");
  Expect(fixture.Create(owner_session, {{"max_uses", 101}}).status == 400,
         "a link has at most 100 uses");
  Expect(fixture.Call("POST", "/api/v1/auth/login-links", owner_session, json::object(),
                      "198.51.100.1", {{"origin", "https://evil.example"}})
                 .status == 403,
         "another origin cannot create a link");
  Expect(fixture.Call("POST", "/api/v1/auth/login-links", owner_session, json::object(),
                      "198.51.100.1", {{"content-type", "text/plain"}})
                 .status == 403,
         "a link request must send JSON");

  fixture.settings.control.links = {.url = "https://example.com/naim/",
                                    .login_path = "/login-link#{}"};
  const auto created =
      fixture.Create(owner_session, {{"hours", 2}, {"label", "Support visit"}});
  fixture.settings.control.links = {};
  Expect(created.status == 201, "the owner creates a link");
  const std::string token = created.body.at("token");
  Expect(token.size() == 72 && token.starts_with("naim_ll_"),
         "the token has 256 random bits");
  Expect(created.body.at("login_url") == "https://example.com/naim/login-link#" + token,
         "the link has the public address of the Web UI");
  Expect(created.headers.at("Cache-Control") == "no-store", "the token is not cached");
  const int link_id = created.body.at("link").at("id");
  const auto stored = store.LoadLoginLinkById(link_id);
  Expect(stored.has_value() && stored->token_hash == naim::ComputeSha256Hex(token) &&
             stored->label == "Support visit" && stored->max_uses == 1,
         "the store keeps only the token hash");

  const auto redeemed = fixture.Redeem(token, "198.51.100.20");
  Expect(redeemed.status == 200, "the link signs a person in");
  const auto link_session = CookieToken(redeemed);
  Expect(!link_session.empty(), "the link sets a session cookie");
  Expect(redeemed.body.at("user").at("username") == "owner",
         "the link opens the account of its creator");
  const auto session_record =
      store.LoadActiveAuthSession(naim::ComputeSha256Hex(link_session));
  Expect(session_record.has_value() && session_record->login_link_id == link_id &&
             session_record->session_kind == "web" &&
             session_record->expires_at == stored->expires_at,
         "the session ends together with the link");

  const auto state = fixture.Call("GET", "/api/v1/auth/state", link_session);
  Expect(state.body.at("authenticated") == true &&
             state.body.at("login_link").at("owner") == "owner" &&
             state.body.at("login_link").at("link_id") == link_id,
         "the state names the login link session");
  Expect(fixture.Call("GET", "/api/v1/auth/state", owner_session)
             .body.at("login_link")
             .is_null(),
         "a passkey session is not a login link session");

  Expect(fixture.Redeem(token, "198.51.100.21").status == 403,
         "a link with one use cannot sign in twice");

  // A link session cannot change credentials or users.
  Expect(fixture.Create(link_session).status == 403,
         "a link session cannot create a login link");
  Expect(fixture.Call("GET", "/api/v1/auth/login-links", link_session).status == 403,
         "a link session cannot list login links");
  Expect(fixture.Call("DELETE", "/api/v1/auth/login-links/" + std::to_string(link_id),
                      link_session)
                 .status == 403,
         "a link session cannot revoke login links");
  Expect(fixture.Call("POST", "/api/v1/auth/ssh-keys", link_session,
                      {{"public_key", "ssh-ed25519 AAAA test"}})
                 .status == 403,
         "a link session cannot add an SSH key");
  Expect(fixture.Call("GET", "/api/v1/auth/ssh-keys", link_session).status == 200,
         "a link session can read the SSH keys");
  Expect(fixture.Call("POST", "/api/v1/auth/invites", link_session, json::object())
                 .status == 403,
         "a link session cannot invite users");
  Expect(fixture.Call("PATCH", "/api/v1/auth/users/" + std::to_string(owner.id),
                      link_session, {{"role", "user"}})
                 .status == 403,
         "a link session cannot change users");
  Expect(fixture.Call("DELETE",
                      "/api/v1/auth/users/" + std::to_string(owner.id) + "/passkeys/1",
                      link_session)
                 .status == 403,
         "a link session cannot remove passkeys");
  Expect(fixture.Call("POST", "/api/v1/auth/service-accounts", link_session,
                      {{"name", "x"}, {"scopes", {"plane:access"}}})
                 .status == 403,
         "a link session cannot create access keys");
  Expect(fixture.Call("GET", "/api/v1/auth/users", link_session).status == 200,
         "a link session of an administrator can read the users");

  const auto listed = fixture.Call("GET", "/api/v1/auth/login-links", owner_session);
  Expect(listed.status == 200 && listed.body.at("items").size() == 1,
         "the owner lists the links");
  const auto &item = listed.body.at("items").at(0);
  Expect(item.at("use_count") == 1 && item.at("status") == "used_up" &&
             item.at("active_session_count") == 1 &&
             item.at("last_used_ip") == "198.51.100.20" && !item.contains("token") &&
             !item.contains("token_hash"),
         "the list shows uses and sessions, never the token");

  const auto other = store.CreateInvitedUser(
      store.CreateRegistrationInvite(owner.id, naim::ComputeSha256Hex("inv"),
                                     "2099-01-01 00:00:00")
          .token_hash,
      "other");
  const auto other_session = fixture.auth.CreateControllerSession(store, other.id, "web");
  Expect(fixture.Call("DELETE", "/api/v1/auth/login-links/" + std::to_string(link_id),
                      other_session)
                 .status == 404,
         "a user cannot revoke the link of another user");

  const auto revoked = fixture.Call(
      "DELETE", "/api/v1/auth/login-links/" + std::to_string(link_id), owner_session);
  Expect(revoked.status == 200 && revoked.body.at("sessions_revoked") == 1,
         "revoking the link ends its sessions");
  Expect(fixture.Call("GET", "/api/v1/auth/me", link_session).status == 401,
         "the link session stops after the revoke");
  Expect(fixture.Call("GET", "/api/v1/auth/me", owner_session).status == 200,
         "the passkey session of the owner stays");
  Expect(fixture.Call("GET", "/api/v1/auth/login-links", owner_session)
             .body.at("items")
             .empty(),
         "a revoked link leaves the list");
  Expect(fixture.Call("DELETE", "/api/v1/auth/login-links/" + std::to_string(link_id),
                      owner_session)
                 .status == 404,
         "a revoked link cannot be revoked again");

  const auto events = store.LoadAuthAuditEvents(std::nullopt, 200);
  bool create = false;
  bool use = false;
  bool revoke = false;
  for (const auto &event : events) {
    Expect(event.detail_json.find(token) == std::string::npos &&
               event.grant_id.find(token) == std::string::npos,
           "the audit never keeps the token");
    if (event.grant_id != "login-link:" + std::to_string(link_id)) {
      continue;
    }
    create = create || event.event_type == "login_link.create";
    revoke = revoke || event.event_type == "login_link.revoke";
    if (event.event_type == "login_link.use" && event.outcome == "success") {
      const auto detail = json::parse(event.detail_json);
      use = event.remote_addr == "198.51.100.20" &&
            detail.at("user_agent") == "LoginLinkTest/1.0";
    }
  }
  Expect(create && use && revoke, "the audit records create, use and revoke");
  std::cout << "ok: login-link-create-redeem-restrict" << '\n';
}

// A new route below these paths must be closed to link sessions too.
void TestEveryCredentialRouteIsClosed() {
  Fixture fixture;
  auto &store = fixture.store;
  const auto owner = store.CreateBootstrapAdmin("owner");
  const auto owner_session = fixture.auth.CreateControllerSession(store, owner.id, "web");
  const auto link_session =
      CookieToken(fixture.Redeem(fixture.Create(owner_session).body.at("token"), "198.51.100.40"));
  const std::vector<std::string> roots{
      "/api/v1/auth/login-links",     "/api/v1/auth/ssh-keys",
      "/api/v1/auth/users",           "/api/v1/auth/invites",
      "/api/v1/auth/service-accounts", "/api/v1/auth/installation-grants",
      "/api/v1/user-storage",
      "/api/v1/planes/{id}/service-tokens",
      "/api/v1/planes/{id}/service-conversations",
      "/api/v1/training/operators",
      "/api/v1/hostd/release-rollouts",
      "/api/v1/planes/{id}/rendering",
      "/api/v1/training/controller-links"};
  for (const auto &route : naim::operations::RouteTable::Instance().Routes()) {
    // A redeem needs no session, and a controller signs an exchange.
    if (route.path == "/api/v1/auth/login-links/redeem" ||
        route.path == "/api/v1/training/controller-links/exchange" ||
        std::ranges::none_of(roots, [&](const auto &root) {
          return route.path == root || route.path.starts_with(root + "/");
        })) {
      continue;
    }
    Expect(fixture.Call("POST", route.path, link_session, json::object())
                   .body.at("error")
                   .at("code") == "login_link_session_restricted",
           route.path + " must refuse a change by a link session");
  }
  std::cout << "ok: login-link-credential-routes" << '\n';
}

void TestUsesExpiryAndDisabledOwner() {
  Fixture fixture;
  auto &store = fixture.store;
  const auto owner = store.CreateBootstrapAdmin("owner");
  const auto owner_session = fixture.auth.CreateControllerSession(store, owner.id, "web");

  const auto two_uses = fixture.Create(owner_session, {{"max_uses", 2}});
  Expect(two_uses.status == 201 && two_uses.body.at("link").at("max_uses") == 2,
         "the owner can raise the number of uses");
  const std::string token = two_uses.body.at("token");
  Expect(fixture.Redeem(token, "198.51.100.30").status == 200, "first use");
  Expect(fixture.Redeem(token, "198.51.100.31").status == 200, "second use");
  Expect(fixture.Redeem(token, "198.51.100.32").status == 403,
         "no use after the last use");

  const auto default_link = fixture.Create(owner_session);
  Expect(default_link.status == 201 && default_link.body.at("link").at("max_uses") == 1,
         "a link has one use by default");

  naim::LoginLinkRecord expired;
  expired.user_id = owner.id;
  expired.token_hash = naim::ComputeSha256Hex("naim_ll_" + std::string(64, 'a'));
  expired.expires_at = "2000-01-01 00:00:00";
  store.InsertLoginLink(expired);
  Expect(fixture.Redeem("naim_ll_" + std::string(64, 'a'), "198.51.100.33").status == 403,
         "an expired link does not sign in");

  const auto user = store.CreateInvitedUser(
      store.CreateRegistrationInvite(owner.id, naim::ComputeSha256Hex("inv-u"),
                                     "2099-01-01 00:00:00")
          .token_hash,
      "user");
  const auto user_session = fixture.auth.CreateControllerSession(store, user.id, "web");
  const auto user_link = fixture.Create(user_session);
  Expect(user_link.status == 201, "any user can create a link to the own account");
  store.UpdateUserAccess(user.id, "user", true, "2026-12-09 00:00:00");
  Expect(fixture.Redeem(user_link.body.at("token"), "198.51.100.34").status == 403,
         "the link of a disabled user does not sign in");
  std::cout << "ok: login-link-uses-expiry-disabled" << '\n';
}

void TestFailedAttemptLimit() {
  Fixture fixture;
  auto &store = fixture.store;
  const auto owner = store.CreateBootstrapAdmin("owner");
  const auto owner_session = fixture.auth.CreateControllerSession(store, owner.id, "web");
  const std::string token = fixture.Create(owner_session).body.at("token");
  const std::string address = "203.0.113.77";
  for (int attempt = 0; attempt < naim::controller::kLoginLinkMaxFailedAttempts;
       ++attempt) {
    Expect(fixture.Redeem("naim_ll_wrong", address).status == 403,
           "a wrong token is refused");
  }
  const auto blocked = fixture.Redeem(token, address);
  Expect(blocked.status == 429 && blocked.headers.contains("Retry-After"),
         "too many failed attempts block the address");
  Expect(fixture.Redeem(token, "203.0.113.78").status == 200,
         "another address is not blocked");
  std::cout << "ok: login-link-failed-attempt-limit" << '\n';
}

}  // namespace

int login_link_http_service_tests() {
  TestCreateRedeemAndRestrictions();
  TestEveryCredentialRouteIsClosed();
  TestUsesExpiryAndDisabledOwner();
  TestFailedAttemptLimit();
  std::cout << "login_link_http_service_tests passed" << '\n';
  return 0;
}
