#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <stdexcept>
#include <string>

#include "administrator_route_fixture.h"
#include "naim/api/host/release_rollout_http_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/state/sqlite_store.h"

namespace {

using nlohmann::json;
using Fixture = AdministratorRouteFixture<naim::controller::ReleaseRolloutHttpService>;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

const std::string kPath = "/api/v1/hostd/release-rollouts";

json Manifest() {
  return {{"tag", "r1"}, {"images", {{"naim-cli", "registry.example/naim-cli@sha256:1"}}}};
}

void ConnectNode(naim::ControllerStore& store) {
  naim::RegisteredHostRecord host;
  host.node_name = "node-a";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.capabilities_json = json{{"program", "naim-cli"}}.dump();
  host.session_expires_at = naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertRegisteredHost(host);
}

// A request that cannot be recorded starts no rollout.
void TestNeedsTheAuditRecord() {
  Fixture fixture;
  ConnectNode(fixture.store);
  sqlite3* db = nullptr;
  sqlite3_open(fixture.db_path.c_str(), &db);
  const bool closed = sqlite3_exec(db,
                                   "CREATE TRIGGER closed BEFORE INSERT ON auth_audit_events "
                                   "BEGIN SELECT RAISE(ABORT,'the audit is closed'); END",
                                   nullptr, nullptr, nullptr) == SQLITE_OK;
  sqlite3_close(db);
  Expect(closed, "cannot close the audit log");
  Expect(fixture.Call("POST", kPath, fixture.admin_session, {{"manifest", Manifest()}})
                 .status_code == 500,
         "the request must fail");
  Expect(fixture.store.LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt).empty(),
         "a rollout without an audit record must not start");
}

void TestRefusedRequestsQueueNothing() {
  Fixture fixture;
  ConnectNode(fixture.store);
  fixture.ExpectOnlyAdministrator("POST", kPath, {{"manifest", Manifest()}});
  auto incomplete = Manifest();
  incomplete["images"].erase("naim-cli");
  for (const json& body : {json(nullptr), json::array(), json::object(), Manifest(),
                           json{{"manifest", incomplete}},
                           json{{"manifest", Manifest()}, {"message", 1}}}) {
    Expect(fixture.Call("POST", kPath, fixture.admin_session, body).status_code == 400,
           "the route must refuse " + body.dump());
  }
  Expect(fixture.store.LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt).empty(),
         "a refused request must not queue an update");
}

void TestStartsTheRollout() {
  Fixture fixture;
  ConnectNode(fixture.store);
  naim::controller::KnowledgeVaultServiceRecord vault;
  vault.service_id = "kv_default";
  vault.node_name = "node-a";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(fixture.db_path, vault);
  auto manifest = Manifest();
  manifest["images"]["knowledge-runtime"] = "registry.example/knowledge@sha256:2";
  const auto response = fixture.Call("POST", kPath, fixture.admin_session,
                                     {{"manifest", manifest}, {"message", "release r1"}});
  const auto body = json::parse(response.body);
  Expect(response.status_code == 202 && body.at("targeted_nodes") == json::array({"node-a"}),
         "the route must name the nodes that get the update: " + response.body);
  const auto assignments = fixture.store.LoadHostAssignments("node-a", std::nullopt, std::nullopt);
  std::map<std::string, json> updates;
  for (const auto& assignment : assignments) {
    updates[assignment.assignment_type] = json::parse(assignment.desired_state_json);
  }
  Expect(updates.size() == 2 &&
             updates.at("hostd-self-update").at("cli_image") == manifest["images"]["naim-cli"] &&
             updates.at("knowledge-vault-apply").at("image") ==
                 manifest["images"]["knowledge-runtime"],
         "the node and its Knowledge Vault must get the images of the manifest");
  const auto audit = fixture.store.LoadAuthAuditEvents();
  Expect(!audit.empty() && audit.front().event_type == "release.rollout" &&
             audit.front().actor_user_id == fixture.admin,
         "the audit log must name the administrator");
}

}  // namespace

int release_rollout_http_service_tests() {
  TestRefusedRequestsQueueNothing();
  TestNeedsTheAuditRecord();
  TestStartsTheRollout();
  std::cout << "release_rollout_http_service_tests passed\n";
  return 0;
}
