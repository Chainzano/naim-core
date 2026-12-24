#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "default_settings.h"
#include "naim/control/auth/cli_sessions.h"
#include "naim/control/auth/login_links.h"
#include "naim/control/auth/plane_ssh_sign_in.h"
#include "naim/control/auth/secured_connections.h"
#include "naim/control/auth/user_ssh_keys.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

namespace {

using naim::controller::AuditActor;
using naim::controller::AuthSupportService;
using naim::controller::CliSessions;
using naim::controller::LoginLinkRedeemLimiter;
using naim::controller::LoginLinks;
using naim::controller::PlaneSshSignIn;
using naim::controller::SecuredConnections;
using naim::controller::ServiceOutcome;
using naim::controller::ServiceResult;
using naim::controller::SignInCaller;
using naim::controller::UserSshKeys;
using nlohmann::json;

const SignInCaller kCaller{"192.0.2.1", true};

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("sign_in_services_tests: " + message);
  }
}

void ExpectStatus(const ServiceResult& result, ServiceOutcome outcome, const std::string& status) {
  Expect(result.outcome == outcome && result.payload.value("status", "") == status,
         "expected " + status + ", got " + result.payload.dump());
}

class Fixture final {
 public:
  Fixture() : store(folder_.DatabasePath()) {
    store.Initialize();
    admin = store.CreateBootstrapAdmin("owner").id;
    public_key = AddKey("key").public_key;
    fingerprint = auth.ComputeSshPublicKeyFingerprint(public_key);
  }

  naim::UserSshKeyRecord AddKey(const std::string& name) {
    Shell("ssh-keygen -q -t ed25519 -N '' -f '" + Path(name) + "'");
    const auto key = UserSshKeys::Make(name, Read(name + ".pub"));
    UserSshKeys(store).Add(admin, key);
    return store.LoadActiveUserSshKeyByFingerprint(admin, key.fingerprint).value();
  }

  void Sql(const std::string& sql) {
    sqlite3* db = nullptr;
    const auto opened = sqlite3_open(folder_.DatabasePath().c_str(), &db);
    const auto executed = opened == SQLITE_OK
                              ? sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr)
                              : opened;
    const std::string error = db != nullptr ? sqlite3_errmsg(db) : "cannot open database";
    sqlite3_close(db);
    Expect(executed == SQLITE_OK, error);
  }

  void SavePlane(const std::string& name, const std::vector<std::string>& secured_users,
                 bool secured_enabled = true) {
    naim::DesiredState plane;
    plane.plane_name = name;
    plane.plane_mode = naim::PlaneMode::Compute;
    plane.control_root = "/tmp/" + name;
    if (!secured_users.empty()) {
      plane.secured_connection = naim::SecuredConnectionFeatureSpec{secured_enabled, secured_users};
    }
    store.ReplaceDesiredState(plane, 1);
  }
  std::string Sign(const json& challenge, const std::string& purpose,
                   const std::string& key = "key") const {
    std::ofstream(Path("message")) << challenge.at("message").get<std::string>();
    Shell("rm -f '" + Path("message.sig") + "' && ssh-keygen -q -Y sign -f '" + Path(key) +
          "' -n " + purpose + " '" + Path("message") + "' 2>/dev/null");
    return Read("message.sig");
  }
  std::size_t AuditCount(const std::string& event, const std::string& outcome) const {
    std::size_t count = 0;
    for (const auto& item : store.LoadAuthAuditEvents()) {
      count += item.event_type == event && item.outcome == outcome ? 1 : 0;
    }
    return count;
  }

 private:
  static void Shell(const std::string& command) {
    Expect(std::system(command.c_str()) == 0, "the command fails: " + command);
  }
  std::string Path(const std::string& name) const { return (folder_.path / name).string(); }
  std::string Read(const std::string& name) const {
    std::ostringstream text;
    text << std::ifstream(Path(name)).rdbuf();
    return text.str();
  }

  const TestFolder folder_{"sign-in-services"};

 public:
  naim::ControllerStore store;
  AuthSupportService auth;
  int admin = 0;
  std::string public_key;
  std::string fingerprint;
};

void TestLoginLinks() {
  Fixture fixture;
  LoginLinkRedeemLimiter limiter(2, std::chrono::seconds(60), 8);
  LoginLinks links(fixture.store, limiter, naim::test::kDefaultSettings.control.links);
  const AuditActor owner{fixture.admin, "192.0.2.2"};
  for (const json& wrong :
       {json{{"hours", 169}}, json{{"max_uses", "1"}}, json{{"label", "a\nb"}}, json::array()}) {
    bool refused = false;
    try {
      (void)links.Create(wrong, owner);
    } catch (const std::invalid_argument&) {
      refused = true;
    }
    Expect(refused, "a wrong link is made: " + wrong.dump());
  }
  const auto created = links.Create({{"label", " tablet "}}, owner);
  const auto token = created.payload.at("token").get<std::string>();
  const auto id = created.payload.at("link").at("id").get<int>();
  Expect(created.outcome == ServiceOutcome::Created &&
             created.payload.at("link").at("label") == "tablet" &&
             !links.List(fixture.admin).dump().contains(token),
         "wrong link, or the list shows the token");

  const auto login = links.Open(token, {"192.0.2.3", std::string(300, 'a')});
  Expect(login.has_value() && login->payload.at("user").at("username") == "owner" &&
             login->payload.at("login_link").at("link_id") == id &&
             fixture.store.LoadActiveAuthSession(naim::ComputeSha256Hex(login->session_token))
                     ->login_link_id == id,
         "the link gives no session");
  Expect(links.List(fixture.admin).at(0).at("active_session_count") == 1,
         "the list does not count the session");
  ExpectStatus(links.Revoke(id, {fixture.admin + 1, ""}), ServiceOutcome::NotFound, "not_found");
  Expect(links.Revoke(id, owner).payload.at("sessions_revoked") == 1 &&
             !fixture.store.LoadActiveAuthSession(naim::ComputeSha256Hex(login->session_token)),
         "the end of the link does not end its session");

  const std::string guest = "192.0.2.4";
  ExpectStatus(links.Open("wrong", {guest, ""}).error(), ServiceOutcome::Forbidden,
               "login_link_invalid");
  Expect(links.Accepts(guest), "one failure closes the address");
  ExpectStatus(links.Open(token, {guest, ""}).error(), ServiceOutcome::Forbidden,
               "login_link_invalid");
  Expect(!links.Accepts(guest) && links.Accepts("192.0.2.5"), "the limit of attempts is wrong");
  Expect(fixture.AuditCount("login_link.create", "success") == 1 &&
             fixture.AuditCount("login_link.use", "success") == 1 &&
             fixture.AuditCount("login_link.use", "failure") == 2 &&
             fixture.AuditCount("login_link.revoke", "success") == 1,
         "wrong audit events");
}

void TestCliSessions() {
  Fixture fixture;
  CliSessions sessions(fixture.store, fixture.auth);
  ExpectStatus(sessions.Challenge("naim.test", "bob", fixture.fingerprint),
               ServiceOutcome::Forbidden, "forbidden");
  const auto challenge = sessions.Challenge("naim.test", "owner", fixture.fingerprint).payload;
  const auto signature = fixture.Sign(challenge, "naim-cli-auth");
  const auto id = challenge.at("challenge_id").get<std::string>();
  const auto session = sessions.Verify(id, signature, "192.0.2.3");
  Expect(session.outcome == ServiceOutcome::Ok &&
             fixture.store
                     .LoadActiveAuthSession(
                         naim::ComputeSha256Hex(session.payload.at("token").get<std::string>()))
                     ->session_kind == "cli",
         "no session: " + session.payload.dump());
  ExpectStatus(sessions.Verify(id, signature, ""), ServiceOutcome::Gone, "expired");
  const auto second = sessions.Challenge("naim.test", "owner", fixture.fingerprint).payload;
  ExpectStatus(sessions.Verify(second.at("challenge_id"), signature, ""), ServiceOutcome::Forbidden,
               "forbidden");
  Expect(fixture.AuditCount("cli_session.create", "success") == 1 &&
             fixture.AuditCount("cli_session.create", "failure") == 1,
         "wrong audit events");
}

void TestPlaneSignIn() {
  Fixture fixture;
  fixture.SavePlane("open", {});
  PlaneSshSignIn sign_in(fixture.store, fixture.auth);
  const auto challenge = [&](const std::string& plane, const std::string& user) {
    return sign_in.Challenge(
        {{"plane_name", plane}, {"username", user}, {"fingerprint", fixture.fingerprint}}, kCaller);
  };
  ExpectStatus(sign_in.Challenge(json::object(), kCaller), ServiceOutcome::InvalidRequest,
               "bad_request");
  ExpectStatus(challenge("ghost", "owner"), ServiceOutcome::NotFound, "not_found");
  ExpectStatus(challenge("open", "bob"), ServiceOutcome::NotFound, "not_found");
  ExpectStatus(sign_in.Verify("", "", kCaller).error(), ServiceOutcome::InvalidRequest,
               "bad_request");
  const auto issued = challenge("open", "owner").payload;
  const auto id = issued.at("challenge_id").get<std::string>();
  ExpectStatus(sign_in.Verify(id, "wrong", kCaller).error(), ServiceOutcome::Forbidden,
               "forbidden");
  const auto signature = fixture.Sign(issued, "naim-plane-auth");
  const auto session = sign_in.Verify(id, signature, kCaller);
  Expect(
      session.has_value() && session->kind == "ssh" && session->plane_name == "open" &&
          fixture.store.LoadActiveAuthSession(naim::ComputeSha256Hex(session->token), "ssh", "open")
              .has_value(),
      "no session for the plane");
  ExpectStatus(sign_in.Verify(id, signature, kCaller).error(), ServiceOutcome::Gone, "expired");
}

void TestSshSessionKeyRevocation() {
  Fixture fixture;
  fixture.SavePlane("open", {});
  const auto laptop =
      fixture.store.LoadActiveUserSshKeyByFingerprint(fixture.admin, fixture.fingerprint).value();
  const auto phone = fixture.AddKey("phone");
  CliSessions cli(fixture.store, fixture.auth);
  PlaneSshSignIn plane(fixture.store, fixture.auth);
  const auto open_sessions = [&](const naim::UserSshKeyRecord& key) {
    const auto cli_challenge = cli.Challenge("naim.test", "owner", key.fingerprint).payload;
    const auto cli_reply =
        cli.Verify(cli_challenge.at("challenge_id"), fixture.Sign(cli_challenge, "naim-cli-auth",
                                                                 key.label), kCaller.address);
    const auto plane_challenge =
        plane.Challenge({{"plane_name", "open"}, {"username", "owner"},
                         {"fingerprint", key.fingerprint}}, kCaller).payload;
    const auto plane_reply = plane.Verify(plane_challenge.at("challenge_id"),
                                          fixture.Sign(plane_challenge, "naim-plane-auth",
                                                       key.label), kCaller);
    Expect(cli_reply.outcome == ServiceOutcome::Ok && plane_reply.has_value(),
           "the SSH key does not open both sessions");
    return std::vector<std::string>{
        naim::ComputeSha256Hex(cli_reply.payload.at("token").get<std::string>()),
        naim::ComputeSha256Hex(plane_reply->token)};
  };

  const auto laptop_sessions = open_sessions(laptop);
  const auto phone_sessions = open_sessions(phone);
  const auto web = fixture.auth.CreateControllerSession(fixture.store, fixture.admin, "web");
  const auto waiting = cli.Challenge("naim.test", "owner", laptop.fingerprint).payload;
  const auto waiting_signature = fixture.Sign(waiting, "naim-cli-auth", laptop.label);
  for (const auto& hash : laptop_sessions) {
    const auto session = fixture.store.LoadActiveAuthSession(hash);
    Expect(session && session->ssh_key_id == laptop.id, "session does not carry its SSH key");
  }
  Expect(UserSshKeys(fixture.store).Revoke(fixture.admin, laptop.id).outcome == ServiceOutcome::Ok,
         "the first SSH key cannot be revoked");
  for (const auto& hash : laptop_sessions) {
    Expect(!fixture.store.LoadActiveAuthSession(hash), "the revoked key still has a session");
  }
  for (const auto& hash : phone_sessions) {
    const auto session = fixture.store.LoadActiveAuthSession(hash);
    Expect(session && session->ssh_key_id == phone.id, "the second key lost its session");
  }
  Expect(fixture.store.LoadActiveAuthSession(naim::ComputeSha256Hex(web)).has_value() &&
             fixture.store.LoadActiveAuthSessionsForUser(fixture.admin).size() == 3,
         "revocation lists the wrong sessions");
  ExpectStatus(cli.Verify(waiting.at("challenge_id"), waiting_signature, kCaller.address),
               ServiceOutcome::Forbidden, "forbidden");

  const auto invite = fixture.store.CreateRegistrationInvite(
      fixture.admin, "other-account-invite", "2099-01-01 00:00:00");
  const auto other_user = fixture.store.CreateInvitedUser(invite.token_hash, "other");
  Expect(fixture.auth.CreateControllerSession(fixture.store, other_user.id, "ssh", "open",
                                               std::nullopt, phone.id).empty(),
         "a key can open a session for a different account");
  Expect(fixture.auth.CreateControllerSession(fixture.store, fixture.admin, "cli", "",
                                               std::nullopt, laptop.id).empty(),
         "the database accepts the revoked key");
}

void TestLegacyUnboundSshSessions() {
  Fixture fixture;
  // A pre-versioning database carries no registry and no bound SSH key
  // column: dropping both reproduces that state. The version gate skips a
  // database that is already current, so Initialize() only re-runs the
  // baseline DDL for a database without the registry.
  fixture.Sql("DROP TABLE schema_migrations;");
  fixture.Sql("ALTER TABLE auth_sessions DROP COLUMN ssh_key_id;");
  fixture.Sql(
      "INSERT INTO auth_sessions(token_hash, user_id, session_kind, expires_at) "
      "VALUES ('old-cli', 1, 'cli', '2099-01-01 00:00:00'), "
      "('old-ssh', 1, 'ssh', '2099-01-01 00:00:00'), "
      "('old-web', 1, 'web', '2099-01-01 00:00:00');");
  fixture.store.Initialize();
  Expect(!fixture.store.LoadActiveAuthSession("old-cli") &&
             !fixture.store.LoadActiveAuthSession("old-ssh") &&
             fixture.store.LoadActiveAuthSession("old-web").has_value(),
         "the schema upgrade does not close only the unbound SSH sessions");
}

void TestSecuredConnections() {
  Fixture fixture;
  SecuredConnections connections(fixture.store);
  ExpectStatus(connections.Create({{"name", "device"}}), ServiceOutcome::InvalidRequest,
               "bad_request");
  const auto created = connections.Create({{"name", "device"}, {"public_key", fixture.public_key}});
  const auto id = created.payload.at("item").at("id").get<std::string>();
  Expect(created.outcome == ServiceOutcome::Created &&
             created.payload.at("item").at("fingerprint") == fixture.fingerprint,
         "wrong user: " + created.payload.dump());

  fixture.SavePlane("secured", {id});
  fixture.SavePlane("closed", {"scu_other"});
  PlaneSshSignIn sign_in(fixture.store, fixture.auth);
  const auto challenge = [&](const std::string& plane, const SignInCaller& caller) {
    return sign_in.Challenge({{"plane_name", plane}, {"fingerprint", fixture.fingerprint}}, caller);
  };
  ExpectStatus(challenge("secured", {"192.0.2.1", false}), ServiceOutcome::Forbidden, "forbidden");
  ExpectStatus(challenge("closed", kCaller), ServiceOutcome::Forbidden, "forbidden");
  const auto issued = challenge("secured", kCaller).payload;
  const auto signature = fixture.Sign(issued, "naim-plane-auth");
  const auto verify = [&](const SignInCaller& caller) {
    return sign_in.Verify(issued.at("challenge_id"), signature, caller);
  };
  ExpectStatus(verify({"192.0.2.1", false}).error(), ServiceOutcome::Forbidden, "forbidden");
  const auto session = verify(kCaller);
  Expect(
      session.has_value() && session->kind == "secured_ssh" &&
          fixture.store
              .LoadActiveSecuredConnectionSession(naim::ComputeSha256Hex(session->token), "secured")
              .has_value(),
      "no session for the user of the secured connection");

  const auto log = connections.Log(std::nullopt, std::nullopt, 100);
  std::size_t accepted = 0;
  for (const auto& item : log) {
    accepted += item.at("outcome") == "accepted" ? 1 : 0;
  }
  Expect(log.size() == 5 && accepted == 2 &&
             connections.Log("closed", id, 100).at(0).at("message") ==
                 "user is not allowed for secured plane",
         "wrong log: " + log.dump());

  const auto user = *fixture.store.LoadActiveSecuredConnectionUser(id);
  Expect(connections.Change(user, {{"name", "phone"}}).payload.at("item").at("name") == "phone" &&
             connections.List("phone", false).size() == 1,
         "the name does not change");
  ExpectStatus(connections.Change(user, {{"name", " "}}), ServiceOutcome::InvalidRequest,
               "bad_request");
  ExpectStatus(connections.Revoke(user), ServiceOutcome::Ok, "revoked");
  Expect(connections.List(std::nullopt, false).empty() &&
             connections.List(std::nullopt, true).size() == 1,
         "the user is not revoked");
}

void TestSecuredPlaneAdmissionUsesCurrentPolicy() {
  Fixture fixture;
  constexpr char kPlane[] = "secured";
  fixture.SavePlane(kPlane, {});
  fixture.SavePlane("open", {});
  const auto invite = fixture.store.CreateRegistrationInvite(
      fixture.admin, "secured-plane-viewer-invite", "2099-01-01 00:00:00");
  const auto viewer = fixture.store.CreateInvitedUser(invite.token_hash, "viewer");
  const auto ssh_key = fixture.store.LoadActiveUserSshKeyByFingerprint(
      fixture.admin, fixture.fingerprint).value();
  const auto admin_web = fixture.auth.CreateControllerSession(fixture.store, fixture.admin, "web");
  const auto viewer_web = fixture.auth.CreateControllerSession(fixture.store, viewer.id, "web");
  const auto admin_cli = fixture.auth.CreateControllerSession(
      fixture.store, fixture.admin, "cli", "", std::nullopt, ssh_key.id);
  const auto ordinary_ssh = fixture.auth.CreateControllerSession(
      fixture.store, fixture.admin, "ssh", kPlane, std::nullopt, ssh_key.id);
  const auto legacy_service = fixture.auth.CreateControllerSession(
      fixture.store, fixture.admin, "service", kPlane);

  const auto add_key = [&](const std::string& name, const std::string& plane,
                           const std::string& scopes) {
    const auto token = "naim_key_" + name;
    naim::ServiceAccountRecord account;
    account.id = name;
    account.name = name;
    account.plane_name = plane;
    account.token_hash = naim::ComputeSha256Hex(token);
    account.scopes_json = scopes;
    account.expires_at = "2099-01-01 00:00:00";
    fixture.store.InsertServiceAccount(account);
    return token;
  };
  const auto bound_key = add_key("bound", kPlane, R"(["plane:access"])");
  const auto unbound_key = add_key("unbound", "", R"(["plane:access"])");
  const auto wrong_plane_key = add_key("wrong-plane", "open", R"(["plane:access"])");
  const auto no_scope_key = add_key("no-scope", kPlane, R"(["controller:read"])");
  const auto can_open = [&](const std::string& token, const std::string& plane) {
    naim::controller::AuthCredentials request;
    request.method = "GET";
    request.path = "/api/v1/planes/" + plane + "/status";
    request.bearer_token = token;
    return fixture.auth.AuthenticatePlaneRequest(fixture.store, request, plane).has_value();
  };
  for (const auto& token : {admin_web, viewer_web, admin_cli, ordinary_ssh, legacy_service,
                            bound_key, unbound_key}) {
    Expect(can_open(token, kPlane), "the token must be valid before enabling secured access");
  }

  SecuredConnections connections(fixture.store);
  const auto created = connections.Create({{"name", "device"}, {"public_key", fixture.public_key}});
  Expect(created.outcome == ServiceOutcome::Created, "create the allowed secured user");
  const auto user_id = created.payload.at("item").at("id").get<std::string>();
  PlaneSshSignIn sign_in(fixture.store, fixture.auth);
  const auto open_challenge = sign_in.Challenge(
      {{"plane_name", kPlane}, {"username", "owner"}, {"fingerprint", fixture.fingerprint}},
      kCaller);
  Expect(open_challenge.outcome == ServiceOutcome::Ok, "issue an ordinary plane challenge");
  const auto ordinary_signature = fixture.Sign(open_challenge.payload, "naim-plane-auth");

  fixture.SavePlane(kPlane, {user_id});
  for (const auto& [user, token] :
       std::vector<std::pair<std::string, std::string>>{{"web administrator", admin_web},
                                                        {"web viewer", viewer_web},
                                                        {"CLI administrator", admin_cli},
                                                        {"ordinary SSH", ordinary_ssh},
                                                        {"legacy service", legacy_service},
                                                        {"unbound key", unbound_key},
                                                        {"wrong-plane key", wrong_plane_key},
                                                        {"bound key without plane scope", no_scope_key}}) {
    Expect(!can_open(token, kPlane), user + " must not open the secured plane");
  }
  Expect(can_open(bound_key, kPlane), "a key with plane:access must open its bound plane");
  Expect(can_open(admin_web, "open") && can_open(viewer_web, "open"),
         "ordinary web sessions must still open a plane without secured access");
  Expect(!sign_in.Verify(open_challenge.payload.at("challenge_id"), ordinary_signature, kCaller),
         "enabling secured access must invalidate an ordinary pending challenge");

  const auto request_challenge = [&] {
    const auto issued = sign_in.Challenge(
        {{"plane_name", kPlane}, {"fingerprint", fixture.fingerprint}}, kCaller);
    Expect(issued.outcome == ServiceOutcome::Ok, "issue a challenge for the allowed secured user");
    return issued.payload;
  };
  const auto sign_in_secured = [&] {
    const auto issued = request_challenge();
    const auto signature = fixture.Sign(issued, "naim-plane-auth");
    const auto session = sign_in.Verify(issued.at("challenge_id"), signature, kCaller);
    Expect(session.has_value(), "verify a challenge for the allowed secured user");
    Expect(can_open(session->token, kPlane) && !can_open(session->token, "open"),
           "an allowed secured session must open only its own plane");
    return session->token;
  };

  const auto secured_token = sign_in_secured();
  const auto waiting = request_challenge();
  const auto waiting_signature = fixture.Sign(waiting, "naim-plane-auth");
  fixture.SavePlane(kPlane, {"scu_different_user"});
  Expect(!can_open(secured_token, kPlane), "removing the ID must end access for a saved session");
  Expect(!sign_in.Verify(waiting.at("challenge_id"), waiting_signature, kCaller),
         "removing the ID must invalidate a pending secured challenge");

  fixture.SavePlane(kPlane, {user_id});
  const auto before_disable = sign_in_secured();
  fixture.SavePlane(kPlane, {user_id}, false);
  Expect(!can_open(before_disable, kPlane) && can_open(admin_web, kPlane),
         "disabling secured access must close secured sessions and allow ordinary web access");

  fixture.SavePlane(kPlane, {user_id});
  const auto before_revoke = sign_in_secured();
  const auto user = fixture.store.LoadActiveSecuredConnectionUser(user_id).value();
  ExpectStatus(connections.Revoke(user), ServiceOutcome::Ok, "revoked");
  Expect(!can_open(before_revoke, kPlane), "a revoked secured user must lose access");
}

}  // namespace

int sign_in_services_tests() {
  naim::InitializeCrypto();
  TestLoginLinks();
  TestCliSessions();
  TestPlaneSignIn();
  TestSshSessionKeyRevocation();
  TestLegacyUnboundSshSessions();
  TestSecuredConnections();
  TestSecuredPlaneAdmissionUsesCurrentPolicy();
  std::cout << "ok: sign-in services\n";
  return 0;
}
