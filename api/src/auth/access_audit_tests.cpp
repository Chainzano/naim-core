#include <cstdlib>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

#include "naim/api/auth/auth_http_service.h"
#include "naim/control/auth/plane_service_tokens.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

using naim::HttpRequest;
using naim::controller::AuthSupportService;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("access_audit_tests: " + message);
  }
}

// A control node behind a proxy on the same computer.
class Fixture final {
 public:
  Fixture() {
    store.Initialize();
    admin = store.CreateBootstrapAdmin("admin").id;
    naim::ServiceAccountRecord installer;
    installer.id = "sa-installer";
    installer.name = "installer";
    installer.token_hash = naim::ComputeSha256Hex("naim_key_installer");
    installer.scopes_json = R"(["service-accounts:write"])";
    installer.expires_at = "2099-12-31 23:59:59";
    store.InsertServiceAccount(installer);
    session_ = auth_.CreateControllerSession(store, admin, "web");
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  json Call(const std::string& method, const std::string& path, bool with_key,
            const json& body = nullptr) {
    HttpRequest request;
    request.method = method;
    request.path = "/api/v1/auth/" + path;
    request.remote_address = "127.0.0.1";
    request.headers["x-forwarded-for"] = forwarded_for;
    if (with_key) {
      request.headers["authorization"] = "Bearer naim_key_installer";
    } else {
      request.headers["x-naim-session-token"] = session_;
    }
    if (!body.is_null()) {
      request.headers["content-type"] = "application/json";
      request.body = body.dump();
    }
    const auto response =
        service_.HandleRequest(db_path_, naim::controller::RoutedRequest(request));
    Expect(response && response->status_code < 300,
           path + " fails: " + (response ? response->body : std::string("no route")));
    return json::parse(response->body);
  }
  // The last event.
  naim::AuthAuditEventRecord Event(const std::string& type) const {
    const auto events = store.LoadAuthAuditEvents();
    Expect(!events.empty() && events.front().event_type == type, "there is no event " + type);
    Expect(events.front().remote_addr == "198.51.100.7",
           type + " has a wrong address: " + events.front().remote_addr);
    return events.front();
  }

 private:
  const TestFolder folder_{"access-audit"};
  const std::string db_path_ = folder_.DatabasePath();
  AuthSupportService auth_;
  const naim::controller::ControlNodeSettings settings_{.sign_in = {.trust_proxy_headers = true}};
  const naim::controller::AuthHttpService service_{
      naim::controller::AuthHttpSupport(auth_, settings_)};
  std::string session_;

 public:
  naim::ControllerStore store{db_path_};
  int admin = 0;
  // The client sends the first entry itself, and the proxy adds the last one.
  std::string forwarded_for = "203.0.113.9, 198.51.100.7";
};

void TestAccessKeys() {
  Fixture fixture;
  const json body{{"name", "runtime"}, {"scopes", {"controller:read"}}, {"ensure", true}};
  const auto created = fixture.Call("POST", "service-accounts", false, body);
  const auto listed = fixture.Call("GET", "service-accounts", true);
  Expect(listed.contains("items") && !listed.dump().contains(created.at("token").get<std::string>()),
         "an installer can read account metadata without the secret");
  const auto id = created.at("id").get<std::string>();
  const json scopes = json::array({"controller:read"});
  const auto detail = [&](const std::string& type) {
    return json::parse(fixture.Event(type).detail_json);
  };
  Expect(fixture.Event("access_key.issue").actor_user_id == fixture.admin &&
             detail("access_key.issue") ==
                 json{{"id", id}, {"name", "runtime"}, {"change", "create"}, {"scopes", scopes}},
         "the event must identify the administrator who issued the key");
  fixture.Call("POST", "service-accounts", false, body);
  Expect(detail("access_key.issue").at("change") == "replace", "a replacement is not recorded");

  const auto rotated = fixture.Call("POST", "service-accounts/" + id + "/rotate", false);
  const auto event = fixture.Event("access_key.issue");
  Expect(event.actor_user_id == fixture.admin &&
             json::parse(event.detail_json) ==
                 json{{"id", id}, {"name", "runtime"}, {"change", "rotate"}, {"scopes", scopes}},
         "wrong event of a new secret: " + event.detail_json);
  fixture.Call("DELETE", "service-accounts/" + id, false);
  Expect(detail("access_key.revoke") == json{{"id", id}, {"name", "runtime"}},
         "wrong event of a revoked key");
  for (const auto& item : fixture.store.LoadAuthAuditEvents()) {
    Expect(!item.detail_json.contains(created.at("token").get<std::string>()) &&
               !item.detail_json.contains(rotated.at("token").get<std::string>()),
           "the audit log has a secret");
  }
}

void TestUsers() {
  Fixture fixture;
  fixture.Call("DELETE", "users/" + std::to_string(fixture.admin) + "/sessions", false);
  Expect(fixture.Event("user.sessions.revoke").actor_user_id == fixture.admin,
         "wrong user in the event of the sessions");
  // A proxy that sends only its own entry.
  Fixture other;
  other.forwarded_for = "198.51.100.7";
  other.Call("DELETE", "users/" + std::to_string(other.admin) + "/sessions", false);
  (void)other.Event("user.sessions.revoke");
}

void TestPlaneTokens() {
  Fixture fixture;
  naim::DesiredState plane;
  plane.plane_name = "demo";
  plane.plane_mode = naim::PlaneMode::Compute;
  fixture.store.ReplaceDesiredState(plane, 1);
  const naim::controller::AuditActor key{fixture.admin, "198.51.100.7", "sa-installer"};
  naim::controller::PlaneServiceTokens(fixture.store).Save("demo", "sampleapp", "secret", key);
  Expect(json::parse(fixture.Event("plane_service_token.issue").detail_json) ==
             json{{"plane", "demo"}, {"service", "sampleapp"}, {"actor_key_id", "sa-installer"}},
         "the event does not name the key that changes a plane token");
}

}  // namespace

int access_audit_tests() {
  TestAccessKeys();
  TestUsers();
  TestPlaneTokens();
  std::cout << "ok: access audit\n";
  return 0;
}
