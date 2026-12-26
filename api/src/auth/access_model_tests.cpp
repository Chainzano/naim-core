#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "default_settings.h"
#include "naim/api/auth/auth_http_service.h"
#include "naim/api/auth/auth_http_support.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/controller_http_router.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/controller_route_scopes.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/sqlite_store_support.h"
#include "ssh_session_test_support.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthHttpService;
using naim::controller::AuthHttpSupport;
using naim::controller::AuthSupportService;
using naim::controller::InteractionHttpService;
using naim::controller::InteractionHttpSupport;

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

naim::DesiredState BuildPlaneDesiredState(const std::string &plane_name) {
  json value{
      {"version", 2},
      {"plane_name", plane_name},
      {"plane_mode", "llm"},
      {"model",
       {{"source", {{"type", "local"}, {"path", "/models/demo"}}},
        {"materialization", {{"mode", "reference"}, {"local_path", "/models/demo"}}},
        {"served_model_name", plane_name + "-model"}}},
      {"runtime",
       {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"skills", {{"enabled", true}, {"factory_skill_ids", json::array()}}},
      {"app", {{"enabled", false}}},
  };
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  return naim::DesiredStateV2Renderer::Render(value);
}

void AddKey(naim::ControllerStore &store, const std::string &token,
            const std::string &scopes, const std::string &plane_name = "",
            int owner_user_id = 0) {
  naim::ServiceAccountRecord account;
  account.id = "id-" + token;
  account.name = token;
  account.token_hash = naim::ComputeSha256Hex(token);
  account.owner_user_id = owner_user_id;
  account.plane_name = plane_name;
  account.scopes_json = scopes;
  account.expires_at = "2099-01-01 00:00:00";
  store.InsertServiceAccount(account);
}

HttpRequest Request(const std::string &method, const std::string &path,
                    const std::string &credential, std::string body = "") {
  HttpRequest request;
  request.method = method;
  request.path = path;
  request.body = std::move(body);
  if (naim::controller::IsAccessKeyToken(credential)) {
    request.headers["authorization"] = "Bearer " + credential;
  } else if (!credential.empty()) {
    request.headers["cookie"] = "naim.sid=" + credential;
  }
  return request;
}

// Owns the router and the services that the router keeps references to.
struct RouterFixture {
  explicit RouterFixture(const std::string &db_path, const std::string &root)
      : interaction(InteractionHttpSupport(runtime, policy, interaction_runtime,
                                           naim::test::kDefaultSettings.control)),
        router(db_path, root, false, auth, interaction, health, {}, {},
               naim::test::kDefaultSettings, Deps()) {}

  static naim::controller::ControllerHttpRouter::Deps Deps() {
    naim::controller::ControllerHttpRouter::Deps deps;
    deps.build_json_response = [](int status, const json &payload,
                                  const std::map<std::string, std::string> &headers) {
      HttpResponse response;
      response.status_code = status;
      response.content_type = "application/json";
      response.body = payload.dump();
      response.headers = headers;
      return response;
    };
    return deps;
  }

  int Status(const std::string &method, const std::string &path,
             const std::string &credential, const std::string &body = "{}") {
    return router.HandleRequest(Request(method, path, credential, body)).status_code;
  }

  AuthSupportService auth;
  naim::controller::ControllerRuntimeSupportService runtime;
  naim::controller::DesiredStatePolicyService policy;
  naim::controller::InteractionRuntimeSupportService interaction_runtime;
  InteractionHttpService interaction;
  naim::controller::ControllerHealthService health;
  naim::controller::ControllerHttpRouter router;
};

void TestUserAdministrationApi() {
  TempDir temp("naim-user-admin");
  const auto db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  AuthSupportService auth;
  AuthHttpService service{AuthHttpSupport(auth, naim::test::kDefaultSettings)};
  const auto owner = store.CreateBootstrapAdmin("owner");
  store.CreateRegistrationInvite(owner.id, naim::ComputeSha256Hex("invite-r"),
                                 "2099-01-01 00:00:00");
  const auto reader = store.CreateInvitedUser(naim::ComputeSha256Hex("invite-r"),
                                              "reader");
  const auto owner_session = auth.CreateControllerSession(store, owner.id, "web");
  auto reader_session = auth.CreateControllerSession(store, reader.id, "web");
  AddKey(store, "naim_key_owner_plane", R"(["plane:access","controller:read"])", "",
         owner.id);
  const auto call = [&](const std::string &method, const std::string &path,
                        const std::string &credential, const json &body = nullptr,
                        const AuthHttpService *other = nullptr) {
    const auto request = Request(method, path, credential, body.is_null() ? "" : body.dump());
    const auto response = (other == nullptr ? service : *other)
                              .HandleRequest(db_path, naim::controller::RoutedRequest(request));
    Expect(response.has_value(), path + " must be handled");
    return std::make_pair(response->status_code,
                          json::parse(response->body, nullptr, false));
  };
  const std::string users = "/api/v1/auth/users";
  const std::string reader_path = users + "/" + std::to_string(reader.id);
  const std::string owner_path = users + "/" + std::to_string(owner.id);

  Expect(call("GET", users, "").first == 401, "user list needs a login");
  Expect(call("GET", users, reader_session).first == 403,
         "user list needs an administrator");
  Expect(call("GET", users, "naim_key_owner_plane").first == 401,
         "an access key cannot administer users");
  const auto listed = call("GET", users, owner_session);
  Expect(listed.first == 200 && listed.second.at("items").size() == 2 &&
             listed.second.at("items").at(0).at("active_session_count") == 1,
         "an administrator lists users with session counts");
  Expect(call("PATCH", reader_path, owner_session, {{"role", "operator"}}).first == 400,
         "an unknown role is refused");
  Expect(call("PATCH", reader_path, owner_session, {{"role", "admin"}}).first == 200,
         "a second administrator is allowed");
  Expect(call("PATCH", owner_path, owner_session, {{"role", "user"}}).first == 200,
         "an administrator can leave the role while another remains");
  Expect(call("PATCH", reader_path, reader_session, {{"disabled", true}}).first == 409,
         "the last active administrator cannot be disabled");
  Expect(call("PATCH", reader_path, reader_session, {{"role", "user"}}).first == 409,
         "the last active administrator keeps the role");

  Expect(call("PATCH", owner_path, reader_session, {{"disabled", true}}).first == 200,
         "an administrator disables a user");
  Expect(!auth.AuthenticateControllerUserSession(
                  store, naim::controller::AuthRequestCredentials::From(Request("GET", "/api/v1/state", owner_session)))
              .has_value(),
         "disabling a user revokes the browser sessions");
  Expect(!auth.AuthenticatePlaneRequest(
                  store, naim::controller::AuthRequestCredentials::From(Request("GET", "/api/v1/planes/p/interaction/status",
                                 "naim_key_owner_plane")),
                  "p")
              .has_value(),
         "the keys of a disabled user stop working");
  Expect(call("POST", "/api/v1/auth/login/begin", "", {{"username", "owner"}}).first == 403,
         "a disabled user cannot start a login");
  Expect(call("POST", owner_path + "/recovery-invite", reader_session).first == 409,
         "a disabled user gets no recovery invite");
  Expect(call("PATCH", owner_path, reader_session, {{"disabled", false}}).first == 200,
         "an administrator enables a user");

  store.InsertWebAuthnCredential({0, owner.id, "credential-a", "public-key", 0,
                                  R"(["internal"])", "", "", ""});
  const auto passkeys = call("GET", owner_path + "/passkeys", reader_session);
  Expect(passkeys.first == 200 && passkeys.second.at("items").size() == 1,
         "an administrator lists passkeys");
  const auto passkey_id = passkeys.second.at("items").at(0).at("id").get<int>();
  Expect(call("DELETE", reader_path + "/passkeys/" + std::to_string(passkey_id),
              reader_session).first == 404,
         "a passkey of another user cannot be removed through this user");
  Expect(call("DELETE", owner_path + "/passkeys/" + std::to_string(passkey_id),
              reader_session).first == 200 &&
             store.LoadWebAuthnCredentialsForUser(owner.id).empty(),
         "an administrator removes a passkey");

  Expect(call("POST", owner_path + "/recovery-invite", reader_session)
                 .second.at("invite").at("registration_url") == "",
         "without the address of the Web UI an invite has no link");
  naim::controller::ControlNodeSettings settings;
  settings.control.links = {.url = "https://example.com/naim/", .invite_path = "/register/{}"};
  const AuthHttpService linked{AuthHttpSupport(auth, settings)};
  const auto recovery =
      call("POST", owner_path + "/recovery-invite", reader_session, nullptr, &linked);
  const auto token = recovery.second.at("invite").at("token").get<std::string>();
  Expect(recovery.first == 200 && token.starts_with("naim_inv_") &&
             recovery.second.at("invite").at("registration_url") ==
                 "https://example.com/naim/register/" + token,
         "a recovery invite returns its link once");
  const auto stored = store.LoadRegistrationInviteByTokenHash(naim::ComputeSha256Hex(token));
  Expect(stored.has_value() && stored->target_user_id == owner.id &&
             !store.LoadRegistrationInviteByTokenHash(token).has_value(),
         "only the invite token hash is stored");
  const auto lookup = call("GET", "/api/v1/auth/invite/" + token, "");
  Expect(lookup.first == 200 && lookup.second.at("invite").at("kind") == "recovery" &&
             lookup.second.at("invite").at("username") == "owner",
         "the invite lookup names the recovered user");
  Expect(!call("GET", "/api/v1/auth/invites", reader_session).second.dump().contains(token),
         "the invite list does not show tokens");

  const auto sessions = call("GET", reader_path + "/sessions", reader_session);
  Expect(sessions.first == 200 && sessions.second.at("items").size() == 1 &&
             sessions.second.at("items").at(0).at("id") ==
                 naim::ComputeSha256Hex(reader_session),
         "an administrator lists the sessions of a user");
  const auto second_session = auth.CreateControllerSession(store, reader.id, "web");
  Expect(call("DELETE", reader_path + "/sessions/" + naim::ComputeSha256Hex(second_session),
              reader_session).first == 200 &&
             !auth.AuthenticateControllerUserSession(
                      store, naim::controller::AuthRequestCredentials::From(Request("GET", "/api/v1/state", second_session)))
                  .has_value(),
         "an administrator revokes one session");
  const auto revoked_all = call("DELETE", reader_path + "/sessions", reader_session);
  Expect(revoked_all.first == 200 && revoked_all.second.at("revoked") == 1 &&
             !auth.AuthenticateControllerUserSession(
                      store, naim::controller::AuthRequestCredentials::From(Request("GET", "/api/v1/state", reader_session)))
                  .has_value(),
         "an administrator revokes all sessions of a user");
  Expect(store.LoadAuthAuditEvents().size() >= 7, "user changes are audited");
  std::cout << "ok: user-administration-api" << '\n';
}

void TestPlaneApiAlwaysNeedsCredential() {
  TempDir temp("naim-plane-credential");
  const auto db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  const std::string plane = "open-plane";
  store.ReplaceDesiredState(BuildPlaneDesiredState(plane), 1);
  const auto owner = store.CreateBootstrapAdmin("owner");
  store.CreateRegistrationInvite(owner.id, naim::ComputeSha256Hex("invite-u"),
                                 "2099-01-01 00:00:00");
  const auto user = store.CreateInvitedUser(naim::ComputeSha256Hex("invite-u"), "user");
  RouterFixture fixture(db_path, temp.path.string());
  const auto user_session = fixture.auth.CreateControllerSession(store, user.id, "web");
  naim::AuthSessionRecord legacy;
  legacy.token_hash = naim::ComputeSha256Hex("legacy-plane-session");
  legacy.user_id = owner.id;
  legacy.session_kind = "service";
  legacy.plane_name = plane;
  legacy.expires_at = "2099-01-01 00:00:00";
  store.InsertAuthSession(legacy);
  AddKey(store, "naim_key_bound", R"(["plane:access"])", plane);
  AddKey(store, "naim_key_unbound", R"(["plane:access"])");
  AddKey(store, "naim_key_other_plane", R"(["plane:access"])", "other-plane");
  AddKey(store, "naim_key_no_plane_scope", R"(["controller:read"])");

  const std::string base = "/api/v1/planes/" + plane;
  const std::vector<std::pair<std::string, std::string>> routes{
      {"GET", base + "/interaction/status"},
      {"GET", base + "/interaction/models"},
      {"POST", base + "/interaction/chat/completions"},
      {"GET", base + "/skills"},
      {"GET", base + "/voice-listener/status"},
      {"GET", base + "/voice-maker/voices"},
      {"GET", base + "/apps/chat/"},
      {"GET", base + "/office"},
      {"POST", base + "/office/goals"},
  };
  for (const auto &[method, path] : routes) {
    for (const auto *credential : {"", "naim_key_other_plane", "naim_key_no_plane_scope"}) {
      Expect(fixture.Status(method, path, credential) == 401,
             method + " " + path + " must refuse '" + credential + "'");
    }
    for (const std::string credential :
         {user_session, std::string("naim_key_bound"), std::string("naim_key_unbound")}) {
      Expect(fixture.Status(method, path, credential) != 401,
             method + " " + path + " must accept a plane credential");
    }
    auto legacy_request = Request(method, path, "", "{}");
    legacy_request.headers["x-naim-session-token"] = "legacy-plane-session";
    Expect(fixture.router.HandleRequest(legacy_request).status_code != 401,
           method + " " + path + " must accept a plane-bound service session");
  }
  // A managed role key of the plane can only read the office.
  AddKey(store, "naim_key_role", R"(["agents:invoke","policies:read"])", plane);
  // A user or a program of the plane cannot change its policy or its agents.
  for (const auto &[method, path] : std::vector<std::pair<std::string, std::string>>{
           {"POST", base + "/office-policy/allow"}, {"PUT", base + "/office-workorder"}}) {
    for (const std::string credential :
         {user_session, std::string("naim_key_bound"), std::string("naim_key_unbound"),
          std::string("naim_key_role")}) {
      Expect(fixture.Status(method, path, credential) == 403,
             method + " " + path + " must refuse a plane credential");
    }
    auto service_request = Request(method, path, "", "{}");
    service_request.headers["x-naim-session-token"] = "legacy-plane-session";
    Expect(fixture.router.HandleRequest(service_request).status_code == 401,
           method + " " + path + " must refuse a service session of the plane");
  }
  AddKey(store, "naim_key_role_other", R"(["agents:invoke"])", "other-plane");
  for (const auto *path : {"/office", "/office/events"}) {
    Expect(fixture.Status("GET", base + path, "naim_key_role") != 401,
           std::string("a role key must read ") + path);
    Expect(fixture.Status("GET", base + path, "naim_key_role_other") == 401,
           std::string("a role key of an other plane must not read ") + path);
  }
  for (const auto &[method, path] :
       std::vector<std::pair<std::string, std::string>>{
           {"POST", base + "/office/goals"},
           {"GET", base + "/office/goals"},
           {"POST", base + "/office/tasks"},
           {"GET", base + "/skills"}}) {
    Expect(fixture.Status(method, path, "naim_key_role") == 401,
           method + " " + path + " must refuse a role key");
  }
  auto runtime_sync = Request("GET", base + "/skills", "");
  runtime_sync.headers["x-naim-plane-runtime-role"] = "skills";
  runtime_sync.headers["x-naim-plane-runtime-plane"] = plane;
  runtime_sync.headers["x-naim-plane-runtime-instance"] = "missing-instance";
  runtime_sync.headers["x-naim-plane-runtime-node"] = "missing-node";
  Expect(fixture.router.HandleRequest(runtime_sync).status_code == 401,
         "runtime headers of an unknown instance are not a credential");
  const auto desired = store.LoadDesiredState(plane);
  const auto skills = std::find_if(
      desired->instances.begin(), desired->instances.end(),
      [](const naim::InstanceSpec &instance) {
        return instance.role == naim::InstanceRole::Skills;
      });
  Expect(skills != desired->instances.end(), "the test plane has a skills instance");
  runtime_sync.headers["x-naim-plane-runtime-instance"] = skills->name;
  runtime_sync.headers["x-naim-plane-runtime-node"] = skills->node_name;
  Expect(fixture.router.HandleRequest(runtime_sync).status_code == 401,
         "runtime headers of a known instance are not a credential without the token");
  const auto token = store.LoadOrCreatePlaneRuntimeToken(plane);
  runtime_sync.headers["authorization"] = "Bearer " + token.substr(0, token.size() - 1) + "x";
  Expect(fixture.router.HandleRequest(runtime_sync).status_code == 401,
         "a wrong plane runtime token is not a credential");
  runtime_sync.headers["authorization"] = "Bearer " + store.LoadOrCreatePlaneRuntimeToken("other");
  Expect(fixture.router.HandleRequest(runtime_sync).status_code == 401,
         "the runtime token of another plane is not a credential");
  runtime_sync.headers["authorization"] = "Bearer " + token;
  Expect(fixture.router.HandleRequest(runtime_sync).status_code != 401,
         "the skills replica syncs with the plane runtime token");
  runtime_sync.method = "POST";
  Expect(fixture.router.HandleRequest(runtime_sync).status_code == 401,
         "the plane runtime token allows only the catalog reads");
  std::cout << "ok: plane-api-always-needs-credential" << '\n';
}

void TestInteractionRuntimeForwardsWithPlaneToken() {
  TempDir temp("naim-plane-runtime-chat");
  const auto db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  const std::string plane = "skills-plane";
  store.ReplaceDesiredState(BuildPlaneDesiredState(plane), 1);
  const auto desired = store.LoadDesiredState(plane);
  const auto interaction = std::find_if(
      desired->instances.begin(), desired->instances.end(),
      [](const naim::InstanceSpec &instance) {
        return instance.role == naim::InstanceRole::Interaction;
      });
  Expect(interaction != desired->instances.end(),
         "the test plane has an interaction instance");
  const auto token = store.LoadOrCreatePlaneRuntimeToken(plane);
  const std::string route = "/api/v1/planes/" + plane + "/interaction/chat/completions";
  const auto runtime_request = [&](const std::string &method, const std::string &path) {
    auto request = Request(method, path, "", "{}");
    request.headers["authorization"] = "Bearer " + token;
    request.headers["x-naim-plane-runtime-role"] = "interaction";
    request.headers["x-naim-plane-runtime-plane"] = plane;
    request.headers["x-naim-plane-runtime-instance"] = interaction->name;
    request.headers["x-naim-plane-runtime-node"] = interaction->node_name;
    return request;
  };
  AuthSupportService auth;
  for (const auto &path : {route, route + "/stream", route + "/prepare"}) {
    const auto principal =
        auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(runtime_request("POST", path)), plane);
    Expect(principal.has_value() && principal->second.plane_name == plane &&
               principal->second.principal_id == "plane-runtime:" + plane,
           "the interaction runtime forwards " + path + " with the plane token");
  }
  auto secured = *desired;
  secured.secured_connection = naim::SecuredConnectionFeatureSpec{true, {"scu-test"}};
  store.ReplaceDesiredState(secured, 2);
  const auto internal = auth.AuthenticatePlaneRequest(
      store, naim::controller::AuthRequestCredentials::From(runtime_request("POST", route)), plane);
  Expect(internal && internal->second.principal_id == "plane-runtime:" + plane,
         "secured access must preserve the authenticated internal interaction route");
  Expect(!auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(runtime_request("GET", route)), plane)
              .has_value(),
         "the plane runtime token allows only POST on the chat routes");
  Expect(!auth.AuthenticatePlaneRequest(
              store, naim::controller::AuthRequestCredentials::From(runtime_request("POST", "/api/v1/planes/" + plane + "/skills")), plane)
              .has_value(),
         "the plane runtime token of the interaction role allows only the chat routes");
  auto wrong_role = runtime_request("POST", route);
  wrong_role.headers["x-naim-plane-runtime-role"] = "skills";
  Expect(!auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(wrong_role), plane).has_value(),
         "only the interaction role forwards chat requests");
  auto unknown_instance = runtime_request("POST", route);
  unknown_instance.headers["x-naim-plane-runtime-instance"] = "missing-instance";
  Expect(!auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(unknown_instance), plane).has_value(),
         "an unknown interaction instance is not a credential");
  auto wrong_token = runtime_request("POST", route);
  wrong_token.headers["authorization"] =
      "Bearer " + store.LoadOrCreatePlaneRuntimeToken("other-plane");
  Expect(!auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(wrong_token), plane).has_value(),
         "the runtime token of another plane is not a credential");
  auto office_request = runtime_request("POST", route);
  office_request.headers["x-naim-plane-runtime-role"] = "office";
  Expect(!auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(office_request), plane).has_value(),
         "the office role needs an office instance");
  // The store keeps the v2 projection and renders the office from it.
  auto with_office = *desired;
  with_office.office_json = R"({"enabled":true})";
  store.ReplaceDesiredState(with_office, 2);
  const auto rendered = store.LoadDesiredState(plane);
  const auto office = std::find_if(
      rendered->instances.begin(), rendered->instances.end(),
      [](const naim::InstanceSpec &instance) {
        return instance.role == naim::InstanceRole::Office;
      });
  Expect(office != rendered->instances.end(), "the plane renders its office");
  office_request.headers["x-naim-plane-runtime-instance"] = office->name;
  office_request.headers["x-naim-plane-runtime-node"] = office->node_name;
  const auto office_principal = auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(office_request), plane);
  Expect(office_principal.has_value() &&
             office_principal->second.principal_id == "plane-office:" + plane &&
             office_principal->second.session_kind == "service",
         "the office calls the model of its plane with the plane token");
  auto office_read = office_request;
  office_read.path = "/api/v1/planes/" + plane + "/office";
  Expect(!auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(office_read), plane).has_value(),
         "the office token allows only the chat routes");
  // The office and its agents cannot permit their own actions.
  RouterFixture fixture(db_path, temp.path.string());
  for (const auto &[method, suffix] : std::vector<std::pair<std::string, std::string>>{
           {"POST", "/office-policy/allow"}, {"PUT", "/office-workorder"}}) {
    auto change = office_request;
    change.method = method;
    change.path = "/api/v1/planes/" + plane + suffix;
    Expect(fixture.router.HandleRequest(change).status_code == 401,
           "the office token must not open " + suffix);
  }
  std::cout << "ok: interaction-runtime-forwards-with-plane-token" << '\n';
}

void TestControllerRouteScopeMatrix() {
  using naim::controller::RequiredControllerServiceScope;
  Expect(RequiredControllerServiceScope("GET", "/api/v1/planes") == "controller:read" &&
             RequiredControllerServiceScope("HEAD", "/api/v1/training/executors") ==
                 "controller:read",
         "every read needs controller:read");
  Expect(RequiredControllerServiceScope("POST", "/api/v1/training/jobs") == "training:write" &&
             !RequiredControllerServiceScope("POST", "/api/v1/training/executors").has_value() &&
             !RequiredControllerServiceScope("PUT", "/api/v1/training/operators/3").has_value() &&
             !naim::controller::IsTrainingOperatorPath("/api/v1/training/operators/3") &&
             !RequiredControllerServiceScope("POST", "/api/v1/state").has_value(),
         "the table maps writes to scopes and closes executor routes to keys");
  for (const auto *path : {"/api/v1/auth/users/3/unknown", "/api/v1/delegation/unknown",
                           "/api/v1/me/notifications/email/unknown"}) {
    Expect(!RequiredControllerServiceScope("GET", path).has_value(),
           std::string(path) + " must not answer an access key");
  }

  TempDir temp("naim-route-scope-matrix");
  const auto db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("admin");
  const auto add_user = [&](const std::string &name, const std::string &role) {
    store.CreateRegistrationInvite(admin.id, naim::ComputeSha256Hex("invite-" + name),
                                   "2099-01-01 00:00:00");
    const auto user =
        store.CreateInvitedUser(naim::ComputeSha256Hex("invite-" + name), name);
    store.UpdateUserAccess(user.id, role, false, "2026-11-20 00:00:00");
    return user;
  };
  const auto operator_user = add_user("trainer", "training_operator");
  const auto reader = add_user("reader", "user");
  RouterFixture fixture(db_path, temp.path.string());
  const auto admin_web = fixture.auth.CreateControllerSession(store, admin.id, "web");
  const auto admin_cli = naim::test::OpenSshSession(store, admin.id, "cli");
  const auto operator_web =
      fixture.auth.CreateControllerSession(store, operator_user.id, "web");
  const auto reader_web = fixture.auth.CreateControllerSession(store, reader.id, "web");

  struct Row {
    std::string method;
    std::string path;
    std::string scope;
  };
  const std::vector<Row> rows{
      {"GET", "/api/v1/state", "controller:read"},
      {"POST", "/api/v1/planes", "planes:write"},
      {"PATCH", "/api/v1/planes/p", "planes:write"},
      {"POST", "/api/v1/planes/p/restart", "planes:write"},
      {"GET", "/api/v1/plane-editor/schema", "controller:read"},
      {"GET", "/api/v1/plane-editor/templates/llm", "controller:read"},
      {"POST", "/api/v1/plane-editor/validation", "planes:write"},
      {"POST", "/api/v1/planes/p/office-policy/allow", "planes:write"},
      {"PUT", "/api/v1/planes/p/office-workorder", "planes:write"},
      {"GET", "/api/v1/model-library/export", "controller:read"},
      {"GET", "/api/v1/model-library/bundle-chunk", "controller:read"},
      {"GET", "/api/v1/model-library/bundle-manifest", "controller:read"},
      {"POST", "/api/v1/model-library/download", "model-library:write"},
      {"POST", "/api/v1/model-library/inspection", "model-library:write"},
      {"POST", "/api/v1/training/jobs", "training:write"},
      {"POST", "/api/v1/skills-factory/skills", "skills:write"},
      {"POST", "/api/v1/hostd/hosts/n1/revoke", "hostd:write"},
      {"POST", "/api/v1/training/executors", ""},
  };
  // The router has no route handlers, so an admitted request ends in 404.
  constexpr int kAdmitted = 404;
  for (const auto &row : rows) {
    const std::string label = row.method + " " + row.path;
    const bool read = row.method == "GET";
    const bool training = row.path.starts_with("/api/v1/training/jobs");
    Expect(fixture.Status(row.method, row.path, "") == 401, label + ": no credential");
    Expect(fixture.Status(row.method, row.path, admin_web) == kAdmitted &&
               fixture.Status(row.method, row.path, admin_cli) == kAdmitted,
           label + ": administrator");
    Expect(fixture.Status(row.method, row.path, reader_web) == (read ? kAdmitted : 403),
           label + ": user");
    Expect(fixture.Status(row.method, row.path, operator_web) ==
               (read || training ? kAdmitted : 403),
           label + ": training operator");
    if (row.scope.empty()) {
      AddKey(store, "naim_key_all_" + std::to_string(&row - rows.data()),
             R"(["controller:read","training:write","planes:write"])");
      Expect(fixture.Status(row.method, row.path,
                            "naim_key_all_" + std::to_string(&row - rows.data())) == 403,
             label + ": no access key can call the route");
      continue;
    }
    const std::string with_scope = "naim_key_with_" + std::to_string(&row - rows.data());
    const std::string without_scope =
        "naim_key_without_" + std::to_string(&row - rows.data());
    const std::string user_owned = "naim_key_user_" + std::to_string(&row - rows.data());
    AddKey(store, with_scope, json::array({row.scope}).dump());
    AddKey(store, without_scope, R"(["plane:access"])");
    AddKey(store, user_owned, json::array({row.scope}).dump(), "", reader.id);
    Expect(fixture.Status(row.method, row.path, with_scope) == kAdmitted,
           label + ": key with the scope");
    Expect(fixture.Status(row.method, row.path, without_scope) == 403,
           label + ": key without the scope");
    Expect(fixture.Status(row.method, row.path, user_owned) == (read ? kAdmitted : 403),
           label + ": a key cannot exceed the role of its owner");
  }
  std::cout << "ok: controller-route-scope-matrix" << '\n';
}

}  // namespace

int access_model_tests() {
  TestUserAdministrationApi();
  TestPlaneApiAlwaysNeedsCredential();
  TestInteractionRuntimeForwardsWithPlaneToken();
  TestControllerRouteScopeMatrix();
  std::cout << "access_model_tests passed" << '\n';
  return 0;
}
