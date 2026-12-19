#include "naim/api/auth/cli_session_http_service.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "naim/api/auth/auth_http_service.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/security/crypto_utils.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthHttpService;
using naim::controller::AuthHttpSupport;
using naim::controller::AuthSupportService;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("cli_session_http_service_tests: " + message);
  }
}

class Fixture final {
 public:
  Fixture()
      : folder_(std::filesystem::temp_directory_path() /
                ("naim-cli-session-" + naim::ComputeSha256Hex(naim::RandomTokenBase64(9)))),
        store((std::filesystem::create_directories(folder_), Database())),
        service_(std::make_unique<AuthHttpService>(AuthHttpSupport(auth, settings_))) {
    store.Initialize();
    admin = store.CreateBootstrapAdmin("owner").id;
    browser = auth.CreateControllerSession(store, admin, "web");
    Shell("ssh-keygen -q -t ed25519 -N '' -f '" + Key() + "'");
    AddKey();
  }
  ~Fixture() {
    std::error_code ignored;
    std::filesystem::remove_all(folder_, ignored);
  }

  void RemovePublicAddress() {
    settings_.sign_in.origin.clear();
    service_ = std::make_unique<AuthHttpService>(AuthHttpSupport(auth, settings_));
  }
  void AddKey() {
    const auto added = Call("POST", "/api/v1/auth/ssh-keys", browser,
                            {{"label", "laptop"}, {"public_key", Read(Key() + ".pub")}});
    Expect(added.status_code == 200, "cannot add the key: " + added.body);
    const auto key = json::parse(added.body).at("ssh_key");
    fingerprint = key.at("fingerprint").get<std::string>();
    key_id = std::to_string(key.at("id").get<int>());
  }
  HttpResponse Call(const std::string& method, const std::string& path, const std::string& session,
                    const json& body = nullptr) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    request.remote_address = remote_address;
    request.headers = {{"host", host},
                       {"content-type", "application/json"},
                       {"x-naim-session-token", session}};
    if (!forwarded_for.empty()) {
      request.headers["x-forwarded-for"] = forwarded_for;
    }
    request.body = body.is_null() ? "" : body.dump();
    const auto response =
        service_->HandleRequest(Database(), naim::controller::RoutedRequest(request));
    Expect(response.has_value(), path + " has no handler");
    return *response;
  }
  json Challenge() {
    const auto response = Call("POST", "/api/v1/auth/cli/challenge", "",
                               {{"username", "owner"}, {"fingerprint", fingerprint}});
    Expect(response.status_code == 200, "no challenge: " + response.body);
    return json::parse(response.body);
  }
  std::string Sign(const std::string& message, const std::string& purpose = "naim-cli-auth") {
    const auto file = (folder_ / "message").string();
    std::ofstream(file) << message;
    std::filesystem::remove(file + ".sig");
    Shell("ssh-keygen -q -Y sign -f '" + Key() + "' -n " + purpose + " '" + file + "' 2>/dev/null");
    return Read(file + ".sig");
  }
  HttpResponse Verify(const json& challenge, const std::string& signature,
                      const std::string& route = "cli") {
    return Call("POST", "/api/v1/auth/" + route + "/verify", "",
                {{"challenge_id", challenge.at("challenge_id")}, {"signature", signature}});
  }
  std::string Login() {
    const auto challenge = Challenge();
    const auto response = Verify(challenge, Sign(challenge.at("message")));
    Expect(response.status_code == 200, "no session: " + response.body);
    return json::parse(response.body).at("token");
  }
  bool OnPlane(const std::string& session) {
    HttpRequest request;
    request.headers["x-naim-session-token"] = session;
    return auth
        .AuthenticatePlaneRequest(
            store, naim::controller::AuthRequestCredentials::From(request), "any")
        .has_value();
  }
  std::string Database() const { return (folder_ / "controller.sqlite").string(); }

 private:
  static void Shell(const std::string& command) {
    Expect(std::system(command.c_str()) == 0, "the command fails: " + command);
  }
  static std::string Read(const std::string& path) {
    std::ostringstream text;
    text << std::ifstream(path).rdbuf();
    return text.str();
  }
  std::string Key() const { return (folder_ / "key").string(); }

  std::filesystem::path folder_;

 public:
  naim::ControllerStore store;
  AuthSupportService auth;
  int admin = 0;
  std::string browser;
  std::string fingerprint;
  std::string key_id;
  std::string host = "NAIM.example.com:8443";
  std::string remote_address = "198.51.100.1";
  std::string forwarded_for;

 private:
  naim::controller::ControlNodeSettings settings_{
      .sign_in = {.origin = "https://naim.Example.com:8443"}};
  std::unique_ptr<AuthHttpService> service_;
};

void TestSignIn() {
  Fixture fixture;
  const auto challenge = fixture.Challenge();
  const auto message = challenge.at("message").get<std::string>();
  Expect(message.starts_with("naim-cli-auth\nnaim.example.com\nowner\n"), "wrong message");
  const auto response = fixture.Verify(challenge, fixture.Sign(message));
  const auto answer = json::parse(response.body);
  Expect(response.status_code == 200 && response.headers.at("Cache-Control") == "no-store" &&
             !response.headers.contains("Set-Cookie") &&
             answer.at("user").at("username") == "owner",
         "wrong session: " + response.body);
  const auto token = answer.at("token").get<std::string>();
  const auto me = fixture.Call("GET", "/api/v1/auth/me", token);
  Expect(me.status_code == 200, "the session is not a person: " + me.body);
  Expect(fixture.OnPlane(token), "the session does not open a plane");
  Expect(fixture.store.LoadAuthAuditEvents().front().event_type == "cli_session.create",
         "there is no audit event");
}

void TestRefusals() {
  Fixture fixture;
  auto challenge = fixture.Challenge();
  const auto signature = fixture.Sign(challenge.at("message"));
  Expect(fixture.Verify(challenge, signature, "ssh").status_code == 410,
         "the sign-in for a plane takes the challenge");
  Expect(fixture.Verify(challenge, fixture.Sign(challenge.at("message"), "naim-plane-auth"))
                 .status_code == 403,
         "a signature for a plane is valid");
  Expect(fixture.Verify(challenge, signature).status_code == 410,
         "a challenge has more than one attempt");
  challenge = fixture.Challenge();
  Expect(fixture.Verify(challenge, fixture.Sign("other")).status_code == 403,
         "another message is valid");

  const auto refuse = [&](const json& body) {
    return fixture.Call("POST", "/api/v1/auth/cli/challenge", "", body);
  };
  const auto unknown_user = refuse({{"username", "bob"}, {"fingerprint", fixture.fingerprint}});
  const auto unknown_key = refuse({{"username", "owner"}, {"fingerprint", "SHA256:none"}});
  Expect(unknown_user.status_code == 403 && unknown_user.body == unknown_key.body,
         "the answer tells which users exist");
  Expect(refuse({{"username", "owner"}}).status_code == 400 && refuse(nullptr).status_code == 400,
         "a wrong body is accepted");
  Expect(fixture.Call("GET", "/api/v1/auth/cli/challenge", "").status_code == 405,
         "a wrong method is accepted");

  // Another server sends its own name, so that the user signs the message.
  const json body{{"username", "owner"}, {"fingerprint", fixture.fingerprint}};
  fixture.host = "other.example.com";
  Expect(refuse(body).status_code == 403, "the message can have the name of another server");
  fixture.RemovePublicAddress();
  fixture.host = "naim.example.com";
  Expect(refuse(body).status_code == 403, "an unknown name is accepted");
  for (const auto* local : {"localhost:18080", "127.0.0.1", "[::1]:18080"}) {
    fixture.host = local;
    fixture.remote_address = "198.51.100.1";
    Expect(refuse(body).status_code == 403, std::string("another computer uses ") + local);
    fixture.remote_address = "127.0.0.1";
    fixture.forwarded_for = "198.51.100.1";
    Expect(refuse(body).status_code == 403, std::string("a caller of a proxy uses ") + local);
    fixture.forwarded_for.clear();
    Expect(refuse(body).status_code == 200, std::string(local) + " is refused");
  }
  // The last administrator cannot be disabled.
  fixture.store.CreateRegistrationInvite(fixture.admin, naim::ComputeSha256Hex("invite"),
                                         "2099-01-01 00:00:00");
  const auto second =
      fixture.store.CreateInvitedUser(naim::ComputeSha256Hex("invite"), "second").id;
  const auto access = [&](int user, const std::string& role, bool disabled) {
    fixture.store.UpdateUserAccess(user, role, disabled, "2026-01-01 00:00:00");
  };
  access(second, "admin", false);
  access(fixture.admin, "admin", true);
  Expect(refuse(body).status_code == 403, "a disabled user gets a challenge");
}

void TestCredentials() {
  Fixture fixture;
  const auto token = fixture.Login();
  for (const auto& [method, path] : std::vector<std::pair<std::string, std::string>>{
           {"POST", "auth/ssh-keys"},
           {"DELETE", "auth/ssh-keys/" + fixture.key_id},
           {"POST", "auth/invites"},
           {"DELETE", "auth/invites/1"},
           {"POST", "auth/service-accounts"},
           {"POST", "auth/service-accounts/a/rotate"},
           {"DELETE", "auth/service-accounts/a"},
           {"POST", "auth/installation-grants"},
           {"DELETE", "auth/installation-grants/a"},
           {"PATCH", "auth/users/1"},
           {"GET", "auth/users/1/sessions"},
           {"DELETE", "auth/users/1/sessions"},
           {"DELETE", "auth/users/1/passkeys/1"},
           {"POST", "auth/users/1/recovery-invite"},
           {"POST", "auth/login-links"},
           {"DELETE", "auth/login-links/1"},
           {"POST", "user-storage"},
           {"POST", "training/controller-links"},
           {"POST", "delegation/peers"},
           {"DELETE", "delegation/peers/a"}}) {
    const auto response = fixture.Call(method, "/api/v1/" + path, token, json::object());
    Expect(response.status_code == 403, method + " " + path + " is open: " + response.body);
  }
  Expect(fixture.Call("GET", "/api/v1/auth/ssh-keys", token).status_code == 200,
         "the keys are not readable");

  // The end of the key ends the sessions, but not that of the browser.
  Expect(fixture.Call("DELETE", "/api/v1/auth/ssh-keys/" + fixture.key_id, fixture.browser)
                 .status_code == 200,
         "cannot delete the key");
  Expect(fixture.Call("GET", "/api/v1/auth/me", token).status_code == 401 &&
             fixture.Call("GET", "/api/v1/auth/me", fixture.browser).status_code == 200,
         "a deleted key has a session");
}

// naim-cli reads the same objects as the browser session of the same user.
void TestReads() {
  Fixture fixture;
  const auto invite = fixture.Call("POST", "/api/v1/auth/invites", fixture.browser, json::object());
  const auto link =
      fixture.Call("POST", "/api/v1/auth/login-links", fixture.browser, {{"label", "tablet"}});
  const auto key =
      fixture.Call("POST", "/api/v1/auth/service-accounts", fixture.browser,
                   {{"name", "ci"}, {"scopes", {"service-accounts:write", "controller:read"}}});
  const auto invite_token =
      json::parse(invite.body).at("invite").at("token").get<std::string>();
  const auto link_token = json::parse(link.body).at("token").get<std::string>();
  const auto secret = json::parse(key.body).at("token").get<std::string>();
  const auto user =
      fixture.store.CreateInvitedUser(naim::ComputeSha256Hex(invite_token), "reader").id;
  fixture.Call("POST", "/api/v1/auth/invites", fixture.browser, json::object());
  const auto user_browser = fixture.auth.CreateControllerSession(fixture.store, user, "web");
  const auto user_console = fixture.auth.CreateControllerSession(fixture.store, user, "cli");
  Expect(fixture.Call("POST", "/api/v1/auth/login-links", user_browser, {{"label", "phone"}})
                 .status_code == 201,
         "a user cannot make a link to the own account");
  const auto console = fixture.Login();

  for (const std::string path : {"users", "users/1", "users/1/passkeys", "invites",
                                 "service-accounts", "login-links"}) {
    const auto read = [&](const std::string& session) {
      return fixture.Call("GET", "/api/v1/auth/" + path, session);
    };
    const auto answer = read(console);
    Expect(answer.status_code == 200 && answer.body == read(fixture.browser).body,
           "the administrator does not read " + path + " as in the browser: " + answer.body);
    for (const auto& text : {invite_token, link_token, secret}) {
      Expect(!answer.body.contains(text) && !answer.body.contains(naim::ComputeSha256Hex(text)),
             path + " shows a secret or its hash");
    }
    const auto own = read(user_console);
    const auto own_browser = read(user_browser);
    Expect(own.status_code == own_browser.status_code && own.body == own_browser.body &&
               (own.status_code == 200) == (path == "login-links"),
           "a user has other rights to " + path + " than in the browser: " + own.body);
    Expect((read(secret).status_code == 200) == (path == "service-accounts"),
           "an access key has other rights to " + path);
  }
  const auto labels = [&](const std::string& session) {
    const auto items =
        json::parse(fixture.Call("GET", "/api/v1/auth/login-links", session).body).at("items");
    return items.size() == 1 ? items.at(0).at("label").get<std::string>() : std::string();
  };
  Expect(labels(console) == "tablet" && labels(user_console) == "phone",
         "a user reads the links of another user");
  Expect(fixture.Call("POST", "/api/v1/auth/login-links", user_console, json::object())
                 .status_code == 403,
         "naim-cli makes a login link");
}

void TestLogout() {
  Fixture fixture;
  const auto second = fixture.Login();
  Expect(fixture.Call("POST", "/api/v1/auth/logout", second, json::object()).status_code == 200 &&
             fixture.Call("GET", "/api/v1/auth/me", second).status_code == 401,
         "the session does not end");
}

// A session for one plane is not a person on the controller.
void TestPlaneSession() {
  Fixture fixture;
  const auto plane =
      fixture.auth.CreateControllerSession(fixture.store, fixture.admin, "ssh", "any");
  Expect(fixture.OnPlane(plane), "the session does not open its plane");
  Expect(fixture.Call("GET", "/api/v1/auth/me", plane).status_code == 401,
         "a session for a plane opens the controller");
}

}  // namespace

int cli_session_http_service_tests() {
  TestSignIn();
  TestRefusals();
  TestCredentials();
  TestReads();
  TestLogout();
  TestPlaneSession();
  return 0;
}
