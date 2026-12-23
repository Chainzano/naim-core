// Access to the Knowledge Vault through the path of a plane.
//
// The requests go through ControllerHttpRouter with the production route
// handlers. The path of a plane reaches the data of the vault of that plane
// and its status. It does not control a vault, and the caller cannot select
// another vault.

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/api/http/controller_http_router.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/api/server/controller_component_factory.h"
#include "naim/control/plane/controller_state_service.h"
#include "naim/control/plane/plane_state_changes.h"
#include "naim/core/platform_compat.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/http_message_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace {

using nlohmann::json;
using naim::HttpResponse;
using naim::controller::AuthSupportService;
using naim::controller::ControllerHttpServerSupport;
using naim::controller::ControllerTimeSupport;
using naim::controller::InteractionHttpService;
using naim::controller::InteractionHttpSupport;
using naim::controller::PlaneHttpService;

constexpr const char* kNotFound = "knowledge vault route not found";
constexpr const char* kAdministratorNeeded =
    "administrator role required for knowledge vault changes";
constexpr const char* kExpiry = "2099-01-01 00:00:00";

class TempFolder {
 public:
  TempFolder()
      : path_(std::filesystem::temp_directory_path() /
              ("naim-plane-vault-" +
               naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12))) {
    std::filesystem::create_directories(path_);
  }
  ~TempFolder() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TempFolder(const TempFolder&) = delete;
  TempFolder& operator=(const TempFolder&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

class PlaneVaultAccessSuite {
 public:
  explicit PlaneVaultAccessSuite(const std::filesystem::path& root)
      : db_path_((root / "controller.sqlite").string()),
        artifacts_root_((root / "artifacts").string()),
        plane_(factory_.CreatePlaneHttpService()),
        interaction_(InteractionHttpSupport(runtime_support_, policy_, interaction_runtime_,
                                            naim::test::kDefaultSettings.control)),
        router_(db_path_, artifacts_root_, false, auth_, interaction_, health_, {},
                Handlers(knowledge_, plane_), naim::test::kDefaultSettings, Deps()) {
    Seed();
  }

  void Run() {
    for (const std::string caller : {"admin", "viewer", "key", "ssh", "secured"}) {
      if (caller == "secured") {
        SetSecuredAccess(true);
        for (const std::string denied : {"viewer", "admin", "key", "ssh"}) {
          Expect(Send(denied, "GET", Path("alpha", "/status"), "").status_code == 401,
                 denied + " must not read the vault of a secured plane");
        }
        Expect(Send("admin", "GET", "/api/v1/planes/alpha", "").status_code == 200,
               "the controller administrator can still manage a secured plane");
      }
      ControlRoutesAreNotOpen(caller);
      MaintenanceIsNotOpen(caller);
      OtherFormsOfThePathAreNotOpen(caller);
      OtherFormsOfThePrefixAreNotOpen(caller);
      PlaneSelectsTheVault(caller);
      DataRoutesStayOpen(caller);
      if (IsUserSession(caller)) {
        OtherWritesNeedAnAdministrator(caller);
      }
      AppNameDoesNotChangeTheRights(caller);
    }
    SetSecuredAccess(false);
    OtherRoutesKeepTheirRights();
    PurgeNeedsTheDeleteScope();
    OtherFormsWithoutAPlaneAreNotOpen();
    AccessIsCheckedFirst();
    UnregisterNeedsAnAdministrator();
    AdministratorControlsTheVault();
    AccessSessionsAreBoundToThePlane();
    StateCredentialsRequireEditAccess();
  }

 private:
  static std::string Path(const std::string& plane, const std::string& rest) {
    return "/api/v1/planes/" + plane + "/knowledge-vault" + rest;
  }

  void ControlRoutesAreNotOpen(const std::string& caller) {
    const std::string body = R"({"service_id":"kv_other","node_name":"node-a"})";
    for (const std::string plane : {"alpha", "bare"}) {
      for (const std::string action :
           {"/candidates", "/elect", "/apply", "/attach", "/stop", "/unregister"}) {
        for (const std::string method : {"GET", "POST", "PUT", "DELETE"}) {
          if (caller == "key" && method == "DELETE") {
            continue;  // The key has no knowledge:delete.
          }
          ExpectNotFound(caller, method, Path(plane, action), body);
          ExpectNotFound(caller, method, Path(plane, action) + "?service_id=kv_other", body);
        }
      }
    }
    ExpectNoControl(caller);
  }

  void MaintenanceIsNotOpen(const std::string& caller) {
    for (const std::string plane : {"alpha", "bare"}) {
      for (const std::string action : {"/cleanup", "/repair"}) {
        for (const std::string method : {"GET", "POST", "PUT", "DELETE"}) {
          if (caller == "key" && method == "DELETE") {
            continue;  // The key has no knowledge:delete.
          }
          ExpectNotFound(caller, method, Path(plane, action), "{}");
        }
      }
    }
  }

  // These forms are not a path of the Knowledge Vault. The answer is not the
  // same for all callers, but no form controls a vault or a plane.
  void OtherFormsOfThePrefixAreNotOpen(const std::string& caller) {
    for (const std::string prefix : {"alpha//knowledge-vault", "alpha/./knowledge-vault",
                                     "/alpha/knowledge-vault", "alpha/Knowledge-Vault",
                                     "alpha/knowledge%2Dvault", "alpha/x/knowledge-vault"}) {
      for (const std::string action : {"/stop", "/apply", "/attach", "/elect", "/cleanup"}) {
        const auto path = "/api/v1/planes/" + prefix + action;
        const auto status = Send(caller, "POST", path, R"({"service_id":"kv_other"})").status_code;
        Expect(status == 404 || status == 403 || status == 401,
               caller + " " + path + " must not be open: " + std::to_string(status));
      }
    }
    ExpectNoControl(caller);
  }

  // The runtime drops empty path segments, the checks of the controller do
  // not. Only the exact form of a path goes to the runtime.
  void OtherFormsOfThePathAreNotOpen(const std::string& caller) {
    for (const std::string rest :
         {"/stop/", "//stop", "/./stop", "/%73top", "/Stop", "/STOP", "/stop%2F", "//cleanup",
          "/cleanup/", "/Cleanup", "/%63leanup", "/blocks//purge-batch", "/blocks/purge-batch/",
          "//blocks/purge-prefix", "/search/", "//search", "/searching", "/blocks/../cleanup",
          "/status/", "//status"}) {
      ExpectNotFound(caller, "POST", Path("alpha", rest), R"({"service_id":"kv_other"})");
    }
    for (const std::string rest : {"/status/", "//status", "/Status", "/%73tatus", "", "/"}) {
      ExpectNotFound(caller, "GET", Path("alpha", rest), "");
    }
    ExpectNoControl(caller);
  }

  void PlaneSelectsTheVault(const std::string& caller) {
    const auto own = Send(caller, "GET", Path("alpha", "/status?service_id=kv_other"), "");
    Expect(own.status_code == 200 && json::parse(own.body).at("service_id") == "kv_alpha",
           caller + ": the status must be the status of the vault of the plane");
    const auto bare = Send(caller, "GET", Path("bare", "/status?service_id=kv_other"), "");
    Expect(bare.status_code == 200 && json::parse(bare.body).at("service_id") == "kv_default",
           caller + ": a plane without a vault must not show the vault of the caller");
    // kv_default is not configured, so the answer names the selected vault.
    for (const std::string rest : {"/search", "/client-sync/push"}) {
      const auto data = Send(caller, "POST", Path("bare", rest + "?service_id=kv_other"),
                             R"({"query":"a","service_id":"kv_other"})");
      Expect(data.status_code == 404 && json::parse(data.body).at("service_id") == "kv_default",
             caller + ": a plane without a vault must not reach the vault of the caller");
    }
  }

  // The vaults have no live node. The answer names the vault that the request
  // got to.
  void DataRoutesStayOpen(const std::string& caller) {
    for (const std::string rest :
         {"/client-sync/export", "/client-sync/push", "/context", "/graph-activity",
          "/graph-neighborhood", "/graph-overview", "/query-route", "/search"}) {
      ExpectOwnVault(caller, "POST", rest);
    }
    for (const std::string rest : {"/blocks/b1", "/heads/h1", "/reviews", "/catalog",
                                   "/replica-merges/status"}) {
      ExpectOwnVault(caller, "GET", rest);
    }
    if (IsUserSession(caller)) {
      return;
    }
    for (const std::string rest :
         {"/blocks", "/capsules", "/catalog", "/log-segments", "/markdown-export",
          "/markdown-import", "/overlays", "/relations", "/replica-merges/trigger",
          "/source-ingest"}) {
      ExpectOwnVault(caller, "POST", rest);
    }
    ExpectOwnVault(caller, "PUT", "/heads/h1");
    ExpectOwnVault(caller, "PUT", "/reviews/r1");
    if (caller == "admin") {
      ExpectOwnVault(caller, "POST", "/blocks/purge-batch");
      ExpectOwnVault(caller, "DELETE", "/sources/s1");
    }
  }

  void ExpectOwnVault(const std::string& caller, const std::string& method,
                      const std::string& rest) {
    const auto response = Send(caller, method, Path("alpha", rest + "?service_id=kv_other"),
                               R"({"query":"a","service_id":"kv_other"})");
    const auto answer = json::parse(response.body, nullptr, false);
    Expect(response.status_code == 503 && answer.is_object() &&
               answer.value("code", "") == "knowledge_vault_hostd_unavailable" &&
               answer.value("service_id", "") == "kv_alpha",
           caller + " " + method + " " + rest + " must reach the vault of the plane: " +
               response.body);
  }

  // A session of a user who is not an administrator reads the vault and
  // synchronizes a client. A route that is not in this list is closed.
  void OtherWritesNeedAnAdministrator(const std::string& caller) {
    for (const std::string rest :
         {"/blocks", "/blocks/purge-batch", "/blocks/purge-prefix", "/capsules", "/catalog",
          "/client-sync", "/client-sync/export/", "/client-sync/other", "/heads", "/log-segments",
          "/markdown-export", "/markdown-import", "/overlays", "/relations",
          "/replica-merges/trigger", "/reviews", "/source-ingest", "/sources", "/new-route"}) {
      ExpectAdministratorNeeded(caller, "POST", Path("alpha", rest));
    }
    for (const std::string method : {"PUT", "PATCH", "DELETE"}) {
      for (const std::string rest : {"/blocks/b1", "/heads/h1", "/relations/r1", "/reviews/r1",
                                     "/sources/s1", "/client-sync/push", "/search"}) {
        ExpectAdministratorNeeded(caller, method, Path("alpha", rest));
      }
    }
  }

  // The last segment is the id of a skill, so this is no route of a vault.
  void OtherRoutesKeepTheirRights() {
    for (const std::string caller : {"admin", "writer"}) {
      const auto response = Send(caller, "DELETE", "/api/v1/planes/alpha/skills/knowledge-vault", "");
      Expect(response.status_code == 404 &&
                 response.body.find("skill 'knowledge-vault' is not attached") != std::string::npos,
             caller + " must reach the skill handler without vault rights: " + response.body);
    }
    for (const std::string caller : {"viewer", "key", "ssh", "secured"}) {
      const auto vault_name =
          Send(caller, "DELETE", "/api/v1/planes/alpha/skills/knowledge-vault", "");
      const auto other_name = Send(caller, "DELETE", "/api/v1/planes/alpha/skills/other", "");
      // Plane session tokens cannot authenticate a controller request.
      const int status = (caller == "ssh" || caller == "secured") ? 401 : 403;
      Expect(vault_name.status_code == status && other_name.status_code == status,
             caller + " must not detach either skill: " + vault_name.body);
    }
  }

  // The plane does not run, so each caller with the rights gets the same answer.
  void AppNameDoesNotChangeTheRights(const std::string& caller) {
    for (const std::string method : {"GET", "POST", "DELETE"}) {
      for (const std::string app : {"other/stop", "knowledge-vault/stop"}) {
        const auto response =
            Send(caller, method, "/api/v1/planes/alpha/apps/" + app, "{}");
        Expect(response.status_code == 409 &&
                   response.body.find("app_plane_not_ready") != std::string::npos,
               caller + " must have the same rights for each app: " + method + " " + app + " " +
                   std::to_string(response.status_code) + " " + response.body);
      }
    }
    ExpectNoControl("a request to an app");
    Expect(Send("", "GET", "/api/v1/planes/alpha/apps/knowledge-vault/stop", "").status_code == 401,
           "an app needs a login");
  }

  void ExpectAdministratorNeeded(const std::string& caller, const std::string& method,
                                 const std::string& path) {
    const auto response = Send(caller, method, path, "{}");
    Expect(response.status_code == 403 &&
               response.body.find(kAdministratorNeeded) != std::string::npos,
           caller + " " + method + " " + path + " must need an administrator: " +
               std::to_string(response.status_code) + " " + response.body);
  }

  // The same rule for the form of a path applies on the path without a plane.
  void OtherFormsWithoutAPlaneAreNotOpen() {
    const std::string vault = "/api/v1/knowledge-vault";
    for (const std::string rest :
         {"/blocks//purge-batch", "/blocks/purge-batch/", "/blocks/./purge-prefix",
          "//blocks/purge-batch", "/blocks/../cleanup", "/cleanup/", "//cleanup"}) {
      const auto path = vault + rest + "?service_id=kv_other";
      ExpectNotFound("admin", "POST", path, "{}");
      ExpectAdministratorNeeded("viewer", "POST", path);
      for (const std::string key : {"key", "archive"}) {
        Expect(Send(key, "POST", path, "{}").status_code == 401,
               key + " must not open the vault without a plane: " + path);
      }
      Expect(Send("archive", "POST", vault + rest + "?service_id=kv_archive", "{}").status_code ==
                 405,
             "an archive is read-only: " + rest);
    }
    Expect(Send("admin", "POST", vault + "/blocks/purge-batch?service_id=kv_other", "{}")
                   .status_code == 503,
           "an administrator must reach the exact form");
  }

  void PurgeNeedsTheDeleteScope() {
    for (const std::string rest : {"/blocks/purge-batch", "/blocks/purge-prefix"}) {
      Expect(Send("key", "POST", Path("alpha", rest), "{}").status_code == 403,
             "a key without knowledge:delete must not purge: " + rest);
    }
  }

  void AccessIsCheckedFirst() {
    for (const std::string rest : {"/stop", "/cleanup", "//stop", "/status"}) {
      Expect(Send("", "POST", Path("alpha", rest), "{}").status_code == 401,
             "a caller without a login must get 401: " + rest);
    }
  }

  void UnregisterNeedsAnAdministrator() {
    const std::string service_id = "kv_orphan";
    const std::string path = "/api/v1/knowledge-vault/unregister";
    AddVault(service_id, R"({"placement_mode":"external"})");
    const naim::controller::KnowledgeVaultServiceRepository repository;
    const auto record = repository.LoadService(db_path_, service_id);
    Expect(record.has_value(), "the test vault must be registered");

    json body{{"service_id", service_id},
              {"expected_node_name", record->node_name},
              {"expected_updated_at", record->updated_at},
              {"confirm", true}};
    for (const std::string caller : {"", "key", "reconciler"}) {
      const auto response = Send(caller, "POST", path, body.dump());
      Expect(response.status_code == 401, caller + " must need a personal session");
    }
    Expect(Send("viewer", "POST", path, body.dump()).status_code == 403,
           "a viewer must not unregister a vault");
    ExpectNotFound("admin", "GET", path, body.dump());
    ExpectNotFound("admin", "POST", Path("alpha", "/unregister"), body.dump());

    const auto preview = Send("admin", "POST", path,
                              json{{"service_id", service_id}, {"confirm", false}}.dump());
    Expect(preview.status_code == 200, "an administrator must get a preview: " + preview.body);
    const auto eligible = json::parse(preview.body);
    Expect(eligible.value("status", "") == "eligible" &&
               eligible.value("node_name", "") == record->node_name &&
               eligible.value("updated_at", "") == record->updated_at,
           "the preview must include the current registration identity");
    Expect(repository.LoadService(db_path_, service_id).has_value(),
           "the preview must keep the vault registration");
    Expect(Send("admin", "POST", path, json{{"service_id", service_id}}.dump()).status_code == 400,
           "a request must specify confirmation");
    auto incomplete = body;
    incomplete.erase("expected_node_name");
    Expect(Send("admin", "POST", path, incomplete.dump()).status_code == 400,
           "confirmation requires the current node name");
    auto stale = body;
    stale["expected_node_name"] = "previous-node";
    Expect(Send("admin", "POST", path, stale.dump()).status_code == 409,
           "confirmation must match the current node name");
    stale = body;
    stale["expected_updated_at"] = "2000-01-01 00:00:00";
    Expect(Send("admin", "POST", path, stale.dump()).status_code == 409,
           "a stale request must not unregister the current vault");
    Expect(repository.LoadService(db_path_, service_id).has_value(),
           "the refused requests must keep the vault registration");

    const auto response = Send("admin", "POST", path, body.dump());
    Expect(response.status_code >= 200 && response.status_code < 300,
           "an administrator must unregister the vault: " + response.body);
    Expect(!repository.LoadService(db_path_, service_id).has_value(),
           "unregister must remove the controller registration");
    Expect(Send("admin", "POST", path, body.dump()).status_code == 404,
           "a second confirmation must report the missing registration");
    Expect(AssignmentCount() == 0, "unregister must not queue a host assignment");
  }

  void AdministratorControlsTheVault() {
    const auto response =
        Send("admin", "POST", "/api/v1/knowledge-vault/stop", R"({"service_id":"kv_other"})");
    Expect(response.status_code < 300, "an administrator must stop a vault: " + response.body);
    Expect(AssignmentCount() == 1, "the stop must queue one assignment");
  }

  void AccessSessionsAreBoundToThePlane() {
    for (const std::string caller : {"ssh", "secured"}) {
      Expect(Send(caller, "GET", Path("other", "/status"), "").status_code == 401,
             caller + ": a session of a plane must not open another plane");
    }
  }

  void StateCredentialsRequireEditAccess() {
    const std::string plane_name = "a-credential-fixture";
    const std::string address = "fixture-app-host.invalid";
    const std::string password = "test-app-host-password-value";
    const std::string environment = "test-instance-environment-value";
    naim::ControllerStore store(db_path_);
    store.Initialize();

    auto fixture = json::parse(naim::SerializeDesiredStateV2Json(Plane(plane_name, "")));
    fixture["placement"]["app_host"] = {
        {"address", address}, {"username", "fixture-user"}, {"password", password}};
    fixture["infer"]["env"] = {{"FIXTURE_API_KEY", environment}};
    constexpr int kGeneration = 7;
    store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(fixture), kGeneration);
    const auto saved = store.LoadDesiredState(plane_name);
    Expect(saved.has_value(), "the credential fixture must have stored desired state");
    const auto original = naim::SerializeDesiredStateJson(*saved);
    Expect(original.find(password) != std::string::npos &&
               original.find(environment) != std::string::npos,
           "the stored fixture must contain both test credentials");

    const auto named_state = [&](const json& states) -> const json& {
      const auto item = std::find_if(states.begin(), states.end(), [&](const json& state) {
        return state.value("plane_name", "") == plane_name;
      });
      Expect(item != states.end(), "the bulk response must include the credential fixture");
      return *item;
    };
    for (const std::string caller : {"viewer", "state-reader", "admin", "state-editor"}) {
      const bool can_edit = caller == "admin" || caller == "state-editor";
      const auto check_state = [&](const json& state, const std::string& where) {
        const auto text = state.dump();
        Expect(text.find("storage_namespace") == std::string::npos,
               caller + ": disk storage identity must stay out of the editor response");
        Expect(state.value("plane_name", "") == plane_name &&
                   text.find(address) != std::string::npos,
               caller + ": " + where + " must keep the plane name and app-host address");
        Expect((text.find(password) != std::string::npos) == can_edit,
               caller + ": " + where + " must expose the password only to editors");
        Expect((text.find(environment) != std::string::npos) == can_edit,
               caller + ": " + where + " must expose environment values only to editors");
      };

      const auto plane_response = Send(caller, "GET", "/api/v1/planes/" + plane_name, "");
      Expect(plane_response.status_code == 200, caller + " must be able to read a plane");
      const auto plane = json::parse(plane_response.body);
      Expect(plane.at("desired_generation") == kGeneration,
             caller + " must see the desired generation of the plane");
      check_state(plane.at("desired_state"), "plane expanded state");
      check_state(plane.at("desired_state_v2"), "plane v2 state");

      const auto state_response = Send(caller, "GET", "/api/v1/state", "");
      Expect(state_response.status_code == 200, caller + " must be able to read controller state");
      const auto state = json::parse(state_response.body);
      check_state(state.at("desired_state"), "controller expanded state");
      check_state(state.at("desired_state_v2"), "controller v2 state");
      check_state(named_state(state.at("desired_states")), "controller expanded state list");
      check_state(named_state(state.at("desired_states_v2")), "controller v2 state list");
      if (!can_edit) {
        const auto password_is_hidden = [&](const HttpResponse& response) {
          return response.body.find(password) == std::string::npos &&
                 response.body.find(environment) == std::string::npos;
        };
        Expect(password_is_hidden(plane_response) && password_is_hidden(state_response),
               caller + " must not receive the stored credentials elsewhere in either response");
      }
    }
    using naim::controller::PlaneStateChanges;
    const naim::controller::ControllerStateService state_service(naim::test::kDefaultSettings.control);
    const auto patched = PlaneStateChanges(db_path_).Patch(
        state_service, plane_name, R"({"patch":{"runtime":{"workers":2}}})",
        PlaneStateChanges::Author::kPerson);
    Expect(patched && patched->at("desired_state_v2").at("runtime").at("workers") == 2 &&
               patched->dump().find(password) != std::string::npos &&
               patched->dump().find(environment) != std::string::npos,
           "an unrelated merge patch must keep the stored credentials");
    const auto after = store.LoadDesiredState(plane_name);
    Expect(after.has_value() && naim::SerializeDesiredStateJson(*after) == original &&
               store.LoadDesiredGeneration(plane_name) == kGeneration,
           "redacting a response must not change stored configuration or generation");
  }

  void ExpectNotFound(const std::string& caller, const std::string& method,
                      const std::string& path, const std::string& body) {
    if (IsUserSession(caller) && method != "GET" && path.starts_with("/api/v1/planes/")) {
      ExpectAdministratorNeeded(caller, method, path);
      return;
    }
    const auto response = Send(caller, method, path, body);
    const auto answer = json::parse(response.body, nullptr, false);
    Expect(response.status_code == 404 && answer.is_object() &&
               answer.value("message", "") == kNotFound,
           caller + " " + method + " " + path + " must not be open: " +
               std::to_string(response.status_code) + " " + response.body);
  }

  void ExpectNoControl(const std::string& caller) const {
    Expect(AssignmentCount() == 0, caller + " must not queue an assignment");
    const naim::controller::KnowledgeVaultServiceRepository repository;
    for (const std::string vault : {"kv_alpha", "kv_other"}) {
      const auto record = repository.LoadService(db_path_, vault);
      Expect(record.has_value() && record->status == "ready", caller + " must not change " + vault);
    }
    Expect(!repository.LoadService(db_path_, "kv_default").has_value(),
           caller + " must not make a vault");
  }

  static bool IsUserSession(const std::string& caller) {
    return caller == "viewer" || caller == "ssh" || caller == "secured";
  }

  static void Expect(bool condition, const std::string& message) {
    if (!condition) {
      throw std::runtime_error(message);
    }
  }

  std::size_t AssignmentCount() const {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    return store.LoadHostAssignments().size();
  }

  HttpResponse Send(const std::string& caller, const std::string& method,
                    const std::string& path, const std::string& body) {
    auto request =
        ControllerHttpServerSupport::ParseHttpRequest(method + " " + path + " HTTP/1.1\r\n\r\n");
    request.body = body;
    request.remote_address = "127.0.0.1";
    request.headers = {{"content-type", "application/json"}, {"host", "naim.test"}};
    if (caller == "admin" || caller == "viewer") {
      request.headers["cookie"] = "naim.sid=" + caller;
    } else if (!caller.empty()) {
      const bool bare = path.starts_with(Path("bare", ""));
      request.headers["authorization"] = "Bearer " + Token(caller, bare ? "bare" : "alpha");
    }
    const naim::controller::ControllerRequestContext::Scope scope(request);
    return router_.HandleRequest(request);
  }

  // A key opens all planes. A session of a plane has its own token.
  static std::string Token(const std::string& caller, const std::string& plane) {
    if (caller == "key" || caller == "writer" || caller == "state-reader" ||
        caller == "state-editor" || caller == "archive" || caller == "reconciler") {
      return "naim_key_" + caller;
    }
    return "token-" + caller + "-" + plane;
  }

  static naim::DesiredState Plane(const std::string& name, const std::string& vault) {
    json value{
        {"version", 2},
        {"plane_name", name},
        {"plane_mode", "llm"},
        {"placement", {{"execution_node", "node-a"}}},
        {"model",
         {{"source", {{"type", "local"}, {"path", "/models/demo"}}},
          {"materialization", {{"mode", "reference"}, {"local_path", "/models/demo"}}},
          {"served_model_name", name + "-model"}}},
        {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
        {"infer", {{"replicas", 1}}},
        {"app", {{"enabled", false}}},
    };
    if (!vault.empty()) {
      value["knowledge"] = {{"enabled", true}, {"service_id", vault}};
    }
    return naim::DesiredStateV2Renderer::Render(value);
  }

  void SetSecuredAccess(bool enabled) {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    for (const std::string name : {"alpha", "bare"}) {
      auto state = Plane(name, name == "alpha" ? "kv_alpha" : "");
      if (enabled) {
        state.secured_connection = naim::SecuredConnectionFeatureSpec{true, {"scu-test"}};
      }
      store.ReplaceDesiredState(state, enabled ? 2 : 3);
    }
  }

  void Seed() {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    const auto admin = store.CreateBootstrapAdmin("admin");
    AddSession(store, admin.id, "web", "admin", "");
    store.CreateRegistrationInvite(admin.id, naim::ComputeSha256Hex("invite"), kExpiry);
    const auto viewer = store.CreateInvitedUser(naim::ComputeSha256Hex("invite"), "viewer");
    Expect(viewer.role != "admin", "the second user must not be an administrator");
    AddSession(store, viewer.id, "web", "viewer", "");
    for (const std::string plane : {"alpha", "bare"}) {
      AddSession(store, viewer.id, "ssh", Token("ssh", plane), plane);
    }
    AddSecuredUser(store);
    AddKey(store, "key", R"(["plane:access","knowledge:read","knowledge:write"])");
    AddKey(store, "writer", R"(["planes:write"])");
    AddKey(store, "state-editor", R"(["controller:read","planes:write"])");
    AddKey(store, "state-reader", R"(["controller:read"])");
    AddKey(store, "archive", R"(["knowledge:archive:read"])");
    AddKey(store, "reconciler", R"(["knowledge:reconcile","knowledge:write","knowledge:delete"])");
    store.ReplaceDesiredState(Plane("alpha", "kv_alpha"), 1);
    store.ReplaceDesiredState(Plane("other", "kv_other"), 1);
    store.ReplaceDesiredState(Plane("bare", ""), 1);
    for (const std::string vault : {"kv_alpha", "kv_other"}) {
      AddVault(vault);
    }
    AddVault("kv_archive", R"({"read_only":true})");
  }

  static void AddSession(naim::ControllerStore& store, int user_id, const std::string& kind,
                         const std::string& token, const std::string& plane) {
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex(token);
    session.user_id = user_id;
    session.session_kind = kind;
    session.plane_name = plane;
    session.expires_at = kExpiry;
    if (kind == "ssh") {
      const auto keys = store.LoadActiveUserSshKeys(user_id);
      if (keys.empty()) {
        naim::UserSshKeyRecord key;
        key.user_id = user_id;
        key.public_key = "unused in route tests";
        key.fingerprint = "fixture";
        store.InsertUserSshKey(key);
      }
      session.ssh_key_id = store.LoadActiveUserSshKeys(user_id).front().id;
    }
    if (!store.InsertAuthSession(session)) {
      throw std::runtime_error("cannot set up the vault session");
    }
  }

  static void AddSecuredUser(naim::ControllerStore& store) {
    naim::SecuredConnectionUserRecord user;
    user.id = "scu-test";
    user.name = "terminal";
    user.public_key = "ssh-ed25519 AAAATestOnly test@example";
    user.fingerprint = "SHA256:test";
    store.UpsertSecuredConnectionUser(user);
    for (const std::string plane : {"alpha", "bare"}) {
      naim::SecuredConnectionSessionRecord session;
      session.token_hash = naim::ComputeSha256Hex(Token("secured", plane));
      session.user_id = user.id;
      session.plane_name = plane;
      session.expires_at = kExpiry;
      store.InsertSecuredConnectionSession(session);
    }
  }

  static void AddKey(naim::ControllerStore& store, const std::string& name,
                     const std::string& scopes) {
    naim::ServiceAccountRecord account;
    account.id = "id-" + name;
    account.name = name;
    account.token_hash = naim::ComputeSha256Hex(Token(name, ""));
    account.scopes_json = scopes;
    account.expires_at = kExpiry;
    store.InsertServiceAccount(account);
  }

  void AddVault(const std::string& service_id, const std::string& desired_state = "{}") const {
    naim::controller::KnowledgeVaultServiceRecord record;
    record.service_id = service_id;
    record.node_name = "node-a";
    record.image = "knowledge-runtime:test";
    record.status = "ready";
    record.schema_version = "knowledge.v1";
    record.desired_state_json = desired_state;
    record.updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path_, record);
  }

  static std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> Handlers(
      naim::controller::KnowledgeVaultHttpService& knowledge, PlaneHttpService& plane) {
    std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> handlers;
    handlers.push_back(
        std::make_unique<naim::controller::KnowledgeVaultHttpRouteHandler>(knowledge));
    handlers.push_back(std::make_unique<naim::controller::PlaneHttpRouteHandler>(plane));
    return handlers;
  }

  static naim::controller::ControllerHttpRouter::Deps Deps() {
    naim::controller::ControllerHttpRouter::Deps deps;
    deps.build_json_response = &naim::controller::HttpMessageSupport::BuildJsonResponse;
    return deps;
  }

  std::string db_path_;
  std::string artifacts_root_;
  AuthSupportService auth_;
  naim::controller::KnowledgeVaultHttpService knowledge_{naim::test::kDefaultSettings.control};
  naim::controller::ControllerComponentFactory factory_{naim::test::kDefaultSettings};
  PlaneHttpService plane_;
  naim::controller::ControllerRuntimeSupportService runtime_support_;
  naim::controller::DesiredStatePolicyService policy_;
  naim::controller::InteractionRuntimeSupportService interaction_runtime_;
  InteractionHttpService interaction_;
  naim::controller::ControllerHealthService health_;
  naim::controller::ControllerHttpRouter router_;
};

}  // namespace

int plane_vault_access_tests() {
  const TempFolder folder;
  PlaneVaultAccessSuite(folder.path()).Run();
  std::cout << "plane vault access tests passed\n";
  return 0;
}
