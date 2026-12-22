#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <string>

#include "default_settings.h"
#include "naim/control/auth/access_keys.h"
#include "naim/control/auth/first_administrator.h"
#include "naim/control/auth/installation_grants.h"
#include "naim/control/auth/registration_invites.h"
#include "naim/control/auth/user_accounts.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

namespace {

using naim::controller::AccessKeys;
using naim::controller::AuditActor;
using naim::controller::FirstAdministrator;
using naim::controller::InstallationGrants;
using naim::controller::RegistrationInvites;
using naim::controller::ServiceOutcome;
using naim::controller::ServiceResult;
using naim::controller::UserAccounts;
using nlohmann::json;

const AuditActor kInstaller{0, "192.0.2.1"};
const std::string kPlan(64, 'a');
const json kRegistration = {{"credentialID", "passkey-1"},
                            {"credentialPublicKey", "public"},
                            {"counter", 3},
                            {"transports", json::array({"usb"})}};

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectStatus(const ServiceResult& result, ServiceOutcome outcome, const std::string& status) {
  Expect(result.outcome == outcome && result.payload.value("status", "") == status,
         "expected " + status + ", got " + result.payload.dump());
}

class Fixture final {
 public:
  Fixture() : store((folder_.path / "controller.sqlite").string()) {
    store.Initialize();
    admin = FirstAdministrator(store).CreateWithPasskey("admin", kRegistration);
    actor = {admin.id, "192.0.2.2"};
  }

  // Makes an RSA key pair and gives the public key.
  std::string MakeNodeKey() const {
    const auto command = "cd '" + folder_.path.string() +
                         "' && openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "
                         "key.pem 2>/dev/null && openssl pkey -in key.pem -pubout -out key.pub";
    Expect(std::system(command.c_str()) == 0, "openssl makes no key");
    return Read("key.pub");
  }
  json Decrypt(const json& response) const {
    const auto& value = response.at("envelope");
    return json::parse(naim::DecryptWithRsaPrivateKeyPem(
        {value.at("algorithm"), value.at("wrapped_key"), value.at("nonce"), value.at("ciphertext"),
         value.at("tag")},
        Read("key.pem"), response.at("aad").get<std::string>()));
  }
  void Sql(const std::string& text) const {
    sqlite3* db = nullptr;
    Expect(sqlite3_open((folder_.path / "controller.sqlite").string().c_str(), &db) == SQLITE_OK &&
               sqlite3_exec(db, text.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
           "cannot change the test database");
    sqlite3_close(db);
  }
  std::size_t AuditCount(const std::string& event, const std::string& outcome) const {
    std::size_t count = 0;
    for (const auto& item : store.LoadAuthAuditEvents()) {
      count += item.event_type == event && item.outcome == outcome ? 1 : 0;
    }
    return count;
  }

 private:
  std::string Read(const std::string& name) const {
    std::ostringstream text;
    text << std::ifstream(folder_.path / name).rdbuf();
    return text.str();
  }

  const TestFolder folder_{"account-services"};

 public:
  naim::ControllerStore store;
  naim::UserRecord admin;
  AuditActor actor;
};

void TestFirstAdministrator() {
  Fixture fixture;
  const FirstAdministrator first(fixture.store);
  Expect(!first.IsNeeded() && fixture.admin.role == "admin", "the administrator is not made");
  const auto passkeys = fixture.store.LoadWebAuthnCredentialsForUser(fixture.admin.id);
  Expect(passkeys.size() == 1 && passkeys.front().credential_id == "passkey-1" &&
             passkeys.front().counter == 3 && passkeys.front().transports_json == R"(["usb"])",
         "wrong passkey");
  bool refused = false;
  try {
    (void)first.CreateWithPasskey("second", kRegistration);
  } catch (const std::exception&) {
    refused = true;
  }
  Expect(refused, "a second administrator is made without an invite");
}

void TestAccessKeys() {
  Fixture fixture;
  AccessKeys keys(fixture.store);
  const auto create = [&](const json& body) { return keys.Create(body, fixture.actor); };
  const json scopes = json::array({"controller:read"});

  ExpectStatus(create({{"name", "key-mine"}, {"scopes", scopes}}), ServiceOutcome::InvalidRequest,
               "reserved_service_account_name");
  ExpectStatus(create({{"name", "service"}}), ServiceOutcome::InvalidRequest,
               "invalid_service_account");
  ExpectStatus(create({{"name", "service"}, {"scopes", json::array({"all"})}}),
               ServiceOutcome::InvalidRequest, "invalid_service_account_scope");

  const auto created = create({{"name", " service "}, {"scopes", scopes}});
  const auto id = created.payload.at("id").get<std::string>();
  const auto secret = created.payload.at("token").get<std::string>();
  const auto stored = fixture.store.LoadServiceAccountById(id);
  Expect(created.outcome == ServiceOutcome::Created && created.payload.at("ensured") == false &&
             stored->name == "service" && stored->owner_user_id == fixture.admin.id &&
             stored->token_hash == naim::ComputeSha256Hex(secret),
         "wrong new key");
  Expect(keys.List().size() == 1 && !keys.List().dump().contains(secret),
         "the list shows the secret");

  const auto ensured = create({{"name", "service"}, {"scopes", scopes}, {"ensure", true}});
  Expect(ensured.outcome == ServiceOutcome::Ok && ensured.payload.at("id") == id,
         "the key with this name is not used again");

  const auto rotated = keys.Rotate(id, fixture.actor);
  Expect(rotated.outcome == ServiceOutcome::Ok &&
             rotated.payload.at("token") != ensured.payload.at("token") &&
             keys.RevokeById(id, fixture.actor).outcome == ServiceOutcome::Ok,
         "the key has no new secret or is not revoked");
  ExpectStatus(keys.Rotate(id, fixture.actor), ServiceOutcome::Conflict, "service_account_revoked");
  ExpectStatus(keys.RevokeById(id, fixture.actor), ServiceOutcome::Conflict,
               "service_account_revoked");
  ExpectStatus(keys.Rotate("unknown", fixture.actor), ServiceOutcome::NotFound, "not_found");

  auto mcp = AccessKeys::NewFor("key-mine").account;
  mcp.owner_user_id = fixture.admin.id;
  mcp.scopes_json = scopes.dump();
  mcp.expires_at = "2999-01-01 00:00:00";
  fixture.store.InsertServiceAccount(mcp);
  ExpectStatus(keys.Rotate(mcp.id, fixture.actor), ServiceOutcome::Forbidden,
               "mcp_key_owner_required");
  // Made, made again with "ensure", new secret. A refused change has no event.
  Expect(fixture.AuditCount("access_key.issue", "success") == 3 &&
             fixture.AuditCount("access_key.revoke", "success") == 1,
         "a change of a key has not exactly one audit event");
  for (const auto& event : fixture.store.LoadAuthAuditEvents()) {
    if (event.event_type.starts_with("access_key.")) {
      Expect(event.actor_user_id == fixture.admin.id &&
                 event.remote_addr == fixture.actor.origin &&
                 json::parse(event.detail_json).at("id") == id &&
                 json::parse(event.detail_json).at("name") == "service",
             "the audit event does not tell who changed which key: " + event.detail_json);
    }
  }
}

void TestInstallationGrants() {
  Fixture fixture;
  InstallationGrants grants(fixture.store);
  const json accounts = {
      {{"name", "bootstrap"}, {"scopes", json::array({"installation:reconcile"})}},
      {{"name", "runtime"}, {"scopes", json::array({"plane:access"})}}};
  json body = {{"plan_fingerprint", kPlan},
               {"node_public_key_pem", fixture.MakeNodeKey()},
               {"accounts", accounts}};
  const json wrong_fields = {{"plan_fingerprint", "A"}, {"expires_in_seconds", 299}};
  for (const auto& [field, value] : wrong_fields.items()) {
    auto wrong = body;
    wrong[field] = value;
    ExpectStatus(grants.Create(wrong, fixture.actor), ServiceOutcome::InvalidRequest,
                 "invalid_installation_grant");
  }
  auto old_key = AccessKeys::NewFor("runtime").account;
  old_key.scopes_json = "[]";
  old_key.expires_at = "2999-01-01 00:00:00";
  fixture.store.InsertServiceAccount(old_key);
  const auto created = grants.Create(body, fixture.actor);
  Expect(created.outcome == ServiceOutcome::Created && created.payload.at("status") == "pending",
         "the grant is not made");
  const auto token = created.payload.at("token").get<std::string>();
  const auto id = created.payload.at("id").get<std::string>();

  Expect(!grants.Open(std::nullopt, kInstaller) && !grants.Open("wrong", kInstaller) &&
             fixture.AuditCount("installation_grant.exchange", "failure") == 2,
         "a wrong token is accepted or has no audit event");
  const auto exchange = [&](const std::string& plan, const std::string& exchange_id) {
    return grants.Exchange(*grants.Open(token, kInstaller),
                           {{"plan_fingerprint", plan}, {"exchange_id", exchange_id}}, kInstaller);
  };
  ExpectStatus(exchange(std::string(64, 'b'), "one"), ServiceOutcome::Conflict,
               "grant_binding_mismatch");
  const auto done = exchange(kPlan, "one");
  Expect(done.outcome == ServiceOutcome::Ok && !done.payload.dump().contains("naim_key_"),
         "a secret is outside the encrypted part");
  Expect(exchange(kPlan, "one").payload == done.payload, "the same exchange has a new answer");
  std::map<std::string, json> issued;
  for (const auto& event : fixture.store.LoadAuthAuditEvents()) {
    Expect(!event.detail_json.contains("naim_key_"), "the audit log has a secret");
    if (event.event_type == "access_key.issue") {
      const auto detail = json::parse(event.detail_json);
      Expect(issued.emplace(detail.at("name"), detail).second &&
                 event.remote_addr == kInstaller.origin,
             "a key has two events or a wrong address");
    }
  }
  const auto issue = [&fixture](const std::string& name, const std::string& change,
                                const json& scopes) {
    return json{{"id", fixture.store.LoadServiceAccountByName(name)->id},
                {"name", name},
                {"change", change},
                {"scopes", scopes}};
  };
  Expect(issued == std::map<std::string, json>{
                       {"bootstrap", issue("bootstrap", "create",
                                           json::array({"installation:reconcile"}))},
                       {"runtime", issue("runtime", "replace", json::array({"plane:access"}))}},
         "wrong events of the keys of the installation");
  ExpectStatus(exchange(kPlan, "two"), ServiceOutcome::Conflict, "grant_already_exchanged");

  const auto credentials = fixture.Decrypt(done.payload);
  Expect(credentials.at("grant_id") == id && credentials.at("accounts").size() == 2,
         "wrong credentials");
  ExpectStatus(grants.Acknowledge(id, token, {{"receipt", "wrong"}}, kInstaller),
               ServiceOutcome::Forbidden, "grant_ack_failed");
  ExpectStatus(grants.Acknowledge(id, token, {{"receipt", credentials.at("receipt")}}, kInstaller),
               ServiceOutcome::Ok, "acknowledged");
  Expect(!fixture.store.LoadServiceAccountByName("bootstrap")->revoked_at.empty() &&
             fixture.store.LoadServiceAccountByName("runtime")->revoked_at.empty(),
         "the end of the installation revokes the wrong keys");
  Expect(fixture.AuditCount("access_key.revoke", "success") == 1,
         "the revoked key of the installation has no audit event");
  Expect(!grants.Open(token, kInstaller), "the grant is used again");
  ExpectStatus(grants.Revoke(id, fixture.actor), ServiceOutcome::Conflict, "grant_terminal");
}

// The token of a grant for the key "runtime".
std::string NewGrant(Fixture& fixture) {
  const json account = {{"name", "runtime"}, {"scopes", json::array({"plane:access"})}};
  const json body = {{"plan_fingerprint", kPlan},
                     {"node_public_key_pem", fixture.MakeNodeKey()},
                     {"accounts", json::array({account})}};
  return InstallationGrants(fixture.store).Create(body, fixture.actor).payload.at("token");
}

// Two installers have the grant before the first one gets its keys.
void TestExchangesAtTheSameTime() {
  Fixture fixture;
  InstallationGrants grants(fixture.store);
  const auto token = NewGrant(fixture);
  const auto first = *grants.Open(token, kInstaller);
  const auto second = *grants.Open(token, kInstaller);
  const auto exchange = [&grants](const naim::InstallationGrantRecord& grant,
                                  const std::string& id) {
    return grants.Exchange(grant, {{"plan_fingerprint", kPlan}, {"exchange_id", id}}, kInstaller);
  };
  const auto done = exchange(first, "one");
  Expect(done.outcome == ServiceOutcome::Ok, "the first exchange fails");
  const auto key = *fixture.store.LoadServiceAccountByName("runtime");
  ExpectStatus(exchange(second, "two"), ServiceOutcome::Conflict, "grant_exchange_conflict");
  Expect(exchange(second, "one").payload == done.payload, "the same exchange has a new answer");
  const auto kept = *fixture.store.LoadServiceAccountByName("runtime");
  Expect(kept.id == key.id && kept.token_hash == key.token_hash && kept.rotated_at.empty(),
         "the second exchange changes the key");
  Expect(fixture.AuditCount("access_key.issue", "success") == 1 &&
             fixture.AuditCount("installation_grant.exchange", "success") == 1,
         "the second exchange has an event of a new key");
}

// The last step of the exchange fails.
void TestFailedExchange() {
  Fixture fixture;
  InstallationGrants grants(fixture.store);
  const auto token = NewGrant(fixture);
  const auto exchange = [&] {
    return grants.Exchange(*grants.Open(token, kInstaller),
                           {{"plan_fingerprint", kPlan}, {"exchange_id", "one"}}, kInstaller);
  };
  fixture.Sql(
      "CREATE TRIGGER no_exchange BEFORE INSERT ON auth_audit_events "
      "WHEN NEW.event_type = 'installation_grant.exchange' "
      "BEGIN SELECT RAISE(ABORT, 'no event'); END;");
  bool failed = false;
  try {
    (void)exchange();
  } catch (const std::exception&) {
    failed = true;
  }
  Expect(failed && !fixture.store.LoadServiceAccountByName("runtime") &&
             fixture.AuditCount("access_key.issue", "success") == 0 &&
             grants.List().at(0).at("status") == "pending",
         "a failed exchange leaves a key, an event or a used grant");
  fixture.Sql("DROP TRIGGER no_exchange;");
  Expect(exchange().outcome == ServiceOutcome::Ok &&
             fixture.AuditCount("access_key.issue", "success") == 1,
         "the grant does not work after the failure");
}

void TestInvitesAndRecovery() {
  Fixture fixture;
  RegistrationInvites invites(fixture.store, naim::test::kDefaultSettings.control.links);
  UserAccounts users(fixture.store);
  const auto refused = [&](const std::string& token, const std::string& name,
                           ServiceOutcome outcome, const std::string& status) {
    const auto account = invites.Open(token, name);
    Expect(!account.has_value(), "the invite is accepted");
    ExpectStatus(account.error(), outcome, status);
  };
  const auto invite = invites.Create(fixture.admin.id);
  refused("", "reader", ServiceOutcome::InvalidRequest, "bad_request");
  refused("wrong", "reader", ServiceOutcome::NotFound, "not_found");
  refused(invite.token, "", ServiceOutcome::InvalidRequest, "bad_request");
  refused(invite.token, "admin", ServiceOutcome::Conflict, "conflict");
  Expect(invites.Read(invite.token).has_value() && !invites.List().dump().contains(invite.token),
         "the list shows the token");
  const auto passkey = UserAccounts::Passkey({{"credentialID", "reader-key"},
                                              {"credentialPublicKey", "reader-public"}});
  const auto reader = *invites.Accept(*invites.Open(invite.token, "reader"), passkey);
  const auto duplicate = invites.Create(fixture.admin.id);
  Expect(!invites.Accept(*invites.Open(duplicate.token, "another"), passkey) &&
             invites.Read(duplicate.token) && !fixture.store.LoadUserByUsername("another"),
         "duplicate passkey consumed an invitation or left an incomplete account");
  Expect(reader.role == "user" && !invites.Read(invite.token), "the invite is used again");
  const auto unused = invites.Create(fixture.admin.id);
  Expect(invites.Revoke(unused.record.id).outcome == ServiceOutcome::Ok &&
             invites.Revoke(unused.record.id).outcome == ServiceOutcome::NotFound,
         "a revoked invite is revoked again");
  refused(unused.token, "other", ServiceOutcome::NotFound, "not_found");

  const auto recovery = users.InviteToRecover(reader, fixture.actor, invites);
  const auto token = recovery.payload.at("invite").at("token").get<std::string>();
  const auto account = invites.Open(token, "other");
  Expect(account->username == "reader" && account->recovered_user_id == reader.id,
         "a recovery invite uses the name of the request");
  Expect(users.ChangeAccess(reader, {{"disabled", true}}, fixture.actor).outcome ==
                 ServiceOutcome::Ok &&
             !invites.Accept(*account, passkey),
         "a disabled user is recovered");
  refused(token, "", ServiceOutcome::Conflict, "conflict");
  ExpectStatus(users.InviteToRecover(*fixture.store.LoadUserById(reader.id), fixture.actor,
                                     invites),
               ServiceOutcome::Conflict, "user_disabled");
}

void TestUserAccess() {
  Fixture fixture;
  UserAccounts users(fixture.store);
  const auto change = [&](const json& body) {
    return users.ChangeAccess(fixture.admin, body, fixture.actor);
  };
  ExpectStatus(change(json::object()), ServiceOutcome::InvalidRequest, "bad_request");
  ExpectStatus(change({{"role", "owner"}}), ServiceOutcome::InvalidRequest, "invalid_role");
  ExpectStatus(change({{"disabled", 1}}), ServiceOutcome::InvalidRequest, "bad_request");
  ExpectStatus(change({{"disabled", true}}), ServiceOutcome::Conflict, "last_administrator");
  Expect(fixture.AuditCount("user.access.update", "success") == 0,
         "a refused change has an audit event");
  const auto passkey = users.Passkeys(fixture.admin).at(0).at("id").get<int>();
  Expect(users.DeletePasskey(fixture.admin, passkey, fixture.actor).outcome == ServiceOutcome::Ok &&
             fixture.AuditCount("user.passkey.delete", "success") == 1,
         "the passkey is not deleted or has no audit event");
  ExpectStatus(users.DeletePasskey(fixture.admin, passkey, fixture.actor), ServiceOutcome::NotFound,
               "not_found");
  ExpectStatus(users.RevokeSession(fixture.admin, "unknown", fixture.actor),
               ServiceOutcome::NotFound, "not_found");
}

}  // namespace

int account_services_tests() {
  TestFirstAdministrator();
  TestAccessKeys();
  TestInstallationGrants();
  TestExchangesAtTheSameTime();
  TestFailedExchange();
  TestInvitesAndRecovery();
  TestUserAccess();
  std::cout << "ok: account services\n";
  return 0;
}
