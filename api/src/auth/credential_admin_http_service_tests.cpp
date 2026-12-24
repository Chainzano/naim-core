#include <filesystem>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "default_settings.h"
#include "naim/api/auth/auth_http_service.h"
#include "naim/api/auth/auth_http_support.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/plane_service_tokens.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "ssh_session_test_support.h"

namespace {

namespace fs = std::filesystem;
using naim::HttpRequest;
using naim::controller::AuthHttpService;
using naim::controller::AuthHttpSupport;
using naim::controller::AuthSupportService;
using naim::controller::PlaneServiceTokens;
using nlohmann::json;

const std::string kToken = "/api/v1/planes/demo/service-tokens/sampleapp";
const std::string kConversations = "/api/v1/planes/demo/service-conversations/sa-1";
const std::string kOperators = "/api/v1/training/operators/";

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct Reply {
  int status = 0;
  json body;
  std::map<std::string, std::string> headers;
};

class Fixture final {
 public:
  Fixture() {
    store.Initialize();
    admin = store.CreateBootstrapAdmin("owner").id;
    user = Invite("user");
    admin_session = auth.CreateControllerSession(store, admin, "web");
    user_session = auth.CreateControllerSession(store, user, "web");
    admin_cli_session = naim::test::OpenSshSession(store, admin, "cli");
    user_cli_session = naim::test::OpenSshSession(store, user, "cli");
    Sql("INSERT INTO planes(name,shared_disk_name,state) VALUES('demo','demo','running')");
    naim::ServiceAccountRecord account;
    account.id = "sa-1";
    account.name = "client";
    account.token_hash = naim::ComputeSha256Hex("naim_key_client");
    account.scopes_json =
        R"(["controller:read","planes:write","training:write","service-accounts:write"])";
    account.expires_at = "2099-12-31 23:59:59";
    store.InsertServiceAccount(account);
    for (const std::string session : {"one", "two"}) {
      Sql("INSERT INTO interaction_sessions(session_id,plane_name,owner_kind) VALUES('" +
          session + "','demo','service_account:sa-1')");
    }
  }
  ~Fixture() {
    std::error_code ignored;
    fs::remove_all(folder_, ignored);
  }

  Reply Call(const std::string& method, const std::string& path, const std::string& session,
             const json& body = nullptr, std::map<std::string, std::string> headers = {}) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    request.remote_address = "198.51.100.1";
    request.headers = std::move(headers);
    if (!session.empty()) {
      request.headers["cookie"] = "naim.sid=" + session;
    }
    request.headers.try_emplace("content-type", "application/json");
    request.body = body.is_null() ? "" : body.dump();
    const auto response =
        service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
    Expect(response.has_value(), path + " must be handled");
    return {response->status_code, json::parse(response->body), response->headers};
  }

  int Invite(const std::string& name) {
    return store
        .CreateInvitedUser(store
                               .CreateRegistrationInvite(admin, naim::ComputeSha256Hex(name),
                                                         "2099-01-01 00:00:00")
                               .token_hash,
                           name)
        .id;
  }

  void Sql(const std::string& text) {
    sqlite3* db = nullptr;
    sqlite3_open(db_path.c_str(), &db);
    const bool done = sqlite3_exec(db, text.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    Expect(done, "cannot run: " + text);
  }

  // The audit events of the type, newest first.
  std::vector<naim::AuthAuditEventRecord> Audit(const std::string& type) const {
    std::vector<naim::AuthAuditEventRecord> events;
    for (const auto& event : store.LoadAuthAuditEvents()) {
      if (event.event_type == type) {
        events.push_back(event);
      }
    }
    return events;
  }

 private:
  fs::path folder_ =
      fs::temp_directory_path() /
      ("naim-credential-admin-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12));

 public:
  std::string db_path = (folder_ / "controller.sqlite").string();
  naim::ControllerStore store{(fs::create_directories(folder_), db_path)};
  AuthSupportService auth;
  AuthHttpService service{AuthHttpSupport(auth, naim::test::kDefaultSettings)};
  int admin = 0;
  int user = 0;
  std::string admin_session;
  std::string user_session;
  std::string admin_cli_session;
  std::string user_cli_session;
};

// Each route with a method that the route has.
std::vector<std::pair<std::string, std::string>> Routes(const Fixture& fixture) {
  const auto operator_path = kOperators + std::to_string(fixture.user);
  return {{"POST", kToken},          {"DELETE", kToken},
          {"GET", kConversations},   {"DELETE", kConversations},
          {"PUT", operator_path},    {"DELETE", operator_path}};
}

void TestOnlyAnAdministratorSession() {
  Fixture fixture;
  auto& store = fixture.store;
  PlaneServiceTokens(store).Save("demo", "sampleapp", "kept",
                                 naim::controller::AuditActor::LocalCommand());
  const auto audit = store.LoadAuthAuditEvents().size();
  const auto ssh = naim::test::OpenSshSession(store, fixture.admin, "ssh", "demo");
  const std::string key = "naim_key_client";
  const auto link = fixture.Call("POST", "/api/v1/auth/login-links", fixture.admin_session,
                                 json::object());
  const auto redeemed = fixture.Call("POST", "/api/v1/auth/login-links/redeem", "",
                                     {{"token", link.body.at("token")}});
  const auto cookie = redeemed.headers.at("Set-Cookie");
  const auto link_session = cookie.substr(9, cookie.find(';') - 9);
  const auto before = store.LoadAuthAuditEvents().size();
  Expect(before > audit, "the link is in the audit log");
  const json body{{"expected_sessions", 2}};
  for (const auto& [method, path] : Routes(fixture)) {
    const auto name = method + " " + path;
    Expect(fixture.Call(method, path, "", body).status == 401, name + " needs a session");
    Expect(fixture.Call(method, path, "", body, {{"authorization", "Bearer " + key}}).status ==
               401,
           name + " refuses an access key");
    for (const auto& user : {fixture.user_session, fixture.user_cli_session}) {
      Expect(fixture.Call(method, path, user, body).status == 403, name + " refuses a user");
    }
    Expect(fixture.Call(method, path, ssh, body).status == 401, name + " refuses an SSH session");
    const auto refused = fixture.Call(method, path, link_session, body);
    Expect(refused.status == 403 &&
               refused.body.at("error").at("code") == "login_link_session_restricted",
           name + " refuses a login link session");
    for (const auto& administrator : {fixture.admin_session, fixture.admin_cli_session}) {
      Expect(fixture.Call(method, path, administrator, body,
                          {{"origin", "https://other.example"}})
                     .status == 403,
             name + " refuses another origin");
    }
    HttpRequest mcp;
    mcp.method = method;
    mcp.path = path;
    mcp.body = body.dump();
    mcp.headers["content-type"] = "application/json";
    mcp.mcp_identity.emplace().owner_user_id = fixture.admin;
    Expect(fixture.service.HandleRequest(fixture.db_path, naim::controller::RoutedRequest(mcp))
                   ->status_code == 403,
           name + " refuses an MCP key of the administrator");
    Expect(fixture.Call("PATCH", path, fixture.admin_session, body).status == 405 &&
               fixture.Call("PATCH", path, fixture.admin_session, body,
                            {{"origin", "https://other.example"}})
                       .status == 405,
           name + " refuses another method");
  }
  Expect(fixture.Call("POST", kToken, fixture.admin_session, body,
                      {{"content-type", "text/plain"}})
                 .status == 403,
         "a POST must send JSON");

  Expect(PlaneServiceTokens(store).Load("demo", "sampleapp") == "kept" &&
             store.LoadUserById(fixture.user)->role == "user" &&
             store.CountInteractionDataForOwner("demo", "service_account:sa-1", std::nullopt)
                     .sessions == 2 &&
             store.LoadAuthAuditEvents().size() == before,
         "a refused request changed data");
}

// A browser and naim-cli give an administrator the same rights.
void TestBothSignIns() {
  for (const std::string kind : {"web", "cli"}) {
    Fixture fixture;
    const auto session = kind == "web" ? fixture.admin_session : fixture.admin_cli_session;
    for (const auto& [method, path] : Routes(fixture)) {
      const auto answer = fixture.Call(method, path, session, {{"expected_sessions", 2}});
      Expect(answer.status == (method == "POST" ? 201 : 200),
             method + " " + path + " refuses a session of the kind " + kind + ": " +
                 answer.body.dump());
    }
    for (const auto& [type, count] : std::map<std::string, std::size_t>{
             {"plane_service_token.issue", 1},
             {"plane_service_token.revoke", 1},
             {"service_conversations.delete", 1},
             {"user.training_role", 2}}) {
      const auto events = fixture.Audit(type);
      Expect(events.size() == count, "the audit has no " + type + " of the kind " + kind);
      for (const auto& event : events) {
        Expect(event.actor_user_id == fixture.admin && event.remote_addr == "198.51.100.1",
               "the audit of " + type + " does not name the administrator");
      }
    }
  }
}

void TestServiceToken() {
  Fixture fixture;
  PlaneServiceTokens tokens(fixture.store);
  const auto first = fixture.Call("POST", kToken, fixture.admin_session, json::object());
  const std::string token = first.body.at("token");
  Expect(first.status == 201 && token.size() == 64 && first.body.at("token_visible_once") == true &&
             first.headers.at("Cache-Control") == "no-store",
         "the answer gives the token one time and forbids a cache");
  Expect(tokens.Load("demo", "sampleapp") == token, "the plane uses the new token");
  const auto second = fixture.Call("POST", kToken, fixture.admin_session, json::object());
  const std::string next = second.body.at("token");
  Expect(next != token && tokens.Load("demo", "sampleapp") == next, "a new token replaces the old one");

  const auto issued = fixture.Audit("plane_service_token.issue");
  Expect(issued.size() == 2 && issued.front().actor_user_id == fixture.admin &&
             issued.front().remote_addr == "198.51.100.1" &&
             json::parse(issued.front().detail_json) ==
                 json{{"plane", "demo"}, {"service", "sampleapp"}},
         "the audit names the administrator, the plane and the service");

  const auto revoked = fixture.Call("DELETE", kToken, fixture.admin_session);
  Expect(revoked.status == 200 && revoked.body.at("status") == "revoked" &&
             !tokens.Load("demo", "sampleapp"),
         "the token is deleted");
  Expect(fixture.Call("DELETE", kToken, fixture.admin_session).body.at("status") == "absent" &&
             fixture.Audit("plane_service_token.revoke").size() == 1,
         "a second revoke changes nothing");
  for (const auto& event : fixture.store.LoadAuthAuditEvents()) {
    Expect(event.detail_json.find(token) == std::string::npos &&
               event.detail_json.find(next) == std::string::npos,
           "the audit contains a token");
  }
  for (const auto& event : fixture.store.LoadEvents()) {
    Expect(event.payload_json.find(next) == std::string::npos &&
               event.message.find(next) == std::string::npos,
           "an event contains a token");
  }

  const std::string plane = "/api/v1/planes/demo/service-tokens/";
  for (const auto& name : {std::string("SampleApp"), std::string("a:b"), std::string("a%2Fb"),
                           std::string(64, 'a')}) {
    Expect(fixture.Call("POST", plane + name, fixture.admin_session, json::object()).status == 400,
           "a wrong service name must be refused: " + name);
  }
  Expect(fixture.Call("POST", "/api/v1/planes/ghost/service-tokens/sampleapp", fixture.admin_session,
                      json::object())
                 .status == 404,
         "an unknown plane has no service");
}

void TestConversations() {
  Fixture fixture;
  const auto shown = fixture.Call("GET", kConversations, fixture.admin_session);
  Expect(shown.status == 200 && shown.body.at("sessions") == 2 &&
             shown.body.at("service_account_name") == "client" &&
             shown.headers.at("Cache-Control") == "no-store",
         "the answer counts the conversations");
  for (const auto& wrong :
       {json(nullptr), json::object(), json{{"expected_sessions", 0}},
        json{{"expected_sessions", -1}}, json{{"expected_sessions", "2"}},
        json{{"expected_sessions", 2.0}}, json{{"expected_sessions", 99999999999LL}},
        json::array({2})}) {
    Expect(fixture.Call("DELETE", kConversations, fixture.admin_session, wrong).status == 400,
           "a delete needs the number of sessions: " + wrong.dump());
  }
  const auto changed = fixture.Call("DELETE", kConversations, fixture.admin_session,
                                    {{"expected_sessions", 3}});
  Expect(changed.status == 409 &&
             changed.body.at("error").at("code") == "session_count_changed" &&
             fixture.Call("GET", kConversations, fixture.admin_session).body.at("sessions") == 2,
         "a different number deletes nothing");
  for (const auto* path : {"/api/v1/planes/ghost/service-conversations/sa-1",
                           "/api/v1/planes/demo/service-conversations/sa-2"}) {
    Expect(fixture.Call("GET", path, fixture.admin_session).status == 404 &&
               fixture.Call("DELETE", path, fixture.admin_session, {{"expected_sessions", 2}})
                       .status == 404,
           std::string(path) + " is unknown");
  }
  const auto deleted = fixture.Call("DELETE", kConversations, fixture.admin_session,
                                    {{"expected_sessions", 2}});
  const auto events = fixture.Audit("service_conversations.delete");
  Expect(deleted.status == 200 && deleted.body.at("status") == "deleted" &&
             fixture.Call("GET", kConversations, fixture.admin_session).body.at("sessions") == 0 &&
             events.size() == 1 && events.front().actor_user_id == fixture.admin,
         "the conversations are deleted and the audit names the administrator");
}

void TestTrainingOperators() {
  Fixture fixture;
  const auto path = kOperators + std::to_string(fixture.user);
  const auto role = [&] { return fixture.store.LoadUserById(fixture.user)->role; };
  const auto granted = fixture.Call("PUT", path, fixture.admin_session);
  Expect(granted.status == 200 && granted.body.at("role") == "training_operator" &&
             role() == "training_operator",
         "the user is a training operator");
  Expect(fixture.Call("DELETE", path, fixture.admin_session).body.at("role") == "user" &&
             role() == "user",
         "the user is an ordinary user again");
  const auto events = fixture.Audit("user.training_role");
  Expect(events.size() == 2 && events.front().actor_user_id == fixture.admin,
         "the audit names the administrator");
  for (const auto* method : {"PUT", "DELETE"}) {
    Expect(fixture.Call(method, kOperators + std::to_string(fixture.admin), fixture.admin_session)
                       .status == 409 &&
               fixture.store.LoadUserById(fixture.admin)->role == "admin",
           "an administrator keeps the role");
    for (const auto* id : {"999", "0", "-1", "1x", "99999999999"}) {
      Expect(fixture.Call(method, std::string(kOperators) + id, fixture.admin_session).status ==
                 404,
             std::string("there is no user ") + id);
    }
  }
}

// Without its audit record, a change must not stay.
void TestFailedAudit() {
  Fixture fixture;
  PlaneServiceTokens tokens(fixture.store);
  const auto operator_path = kOperators + std::to_string(fixture.user);
  tokens.Save("demo", "sampleapp", "kept", naim::controller::AuditActor::LocalCommand());
  fixture.Sql("CREATE TRIGGER closed BEFORE INSERT ON auth_audit_events "
              "BEGIN SELECT RAISE(ABORT, 'the audit is closed'); END");
  Expect(fixture.Call("POST", kToken, fixture.admin_session, json::object()).status == 500 &&
             fixture.Call("DELETE", kToken, fixture.admin_session).status == 500 &&
             fixture.Call("PUT", operator_path, fixture.admin_session).status == 500,
         "a change without an audit record must fail");
  Expect(tokens.Load("demo", "sampleapp") == "kept" &&
             fixture.store.LoadUserById(fixture.user)->role == "user",
         "a change without an audit record must not stay");
}

}  // namespace

int credential_admin_http_service_tests() {
  TestOnlyAnAdministratorSession();
  TestBothSignIns();
  TestServiceToken();
  TestConversations();
  TestTrainingOperators();
  TestFailedAudit();
  std::cout << "credential_admin_http_service_tests passed\n";
  return 0;
}
