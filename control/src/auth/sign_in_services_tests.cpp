#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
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
    Shell("ssh-keygen -q -t ed25519 -N '' -f '" + Path("key") + "'");
    public_key = Read("key.pub");
    fingerprint = auth.ComputeSshPublicKeyFingerprint(public_key);
    UserSshKeys(store).Add(admin, UserSshKeys::Make("laptop", public_key));
  }

  void SavePlane(const std::string& name, const std::vector<std::string>& secured_users) {
    naim::DesiredState plane;
    plane.plane_name = name;
    plane.plane_mode = naim::PlaneMode::Compute;
    plane.control_root = "/tmp/" + name;
    if (!secured_users.empty()) {
      plane.secured_connection = naim::SecuredConnectionFeatureSpec{true, secured_users};
    }
    store.ReplaceDesiredState(plane, 1);
  }
  std::string Sign(const json& challenge, const std::string& purpose) const {
    std::ofstream(Path("message")) << challenge.at("message").get<std::string>();
    Shell("rm -f '" + Path("message.sig") + "' && ssh-keygen -q -Y sign -f '" + Path("key") +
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

}  // namespace

int sign_in_services_tests() {
  naim::InitializeCrypto();
  TestLoginLinks();
  TestCliSessions();
  TestPlaneSignIn();
  TestSecuredConnections();
  std::cout << "ok: sign-in services\n";
  return 0;
}
