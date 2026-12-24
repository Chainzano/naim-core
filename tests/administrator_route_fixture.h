#pragma once

#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <utility>

#include "default_settings.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "ssh_session_test_support.h"

// A controller store with an administrator, a user and an access key, for the
// tests of a route handler that only an administrator can use.
template <class Service>
class AdministratorRouteFixture final {
 public:
  AdministratorRouteFixture() {
    store.Initialize();
    admin = store.CreateBootstrapAdmin("owner").id;
    admin_session = auth.CreateControllerSession(store, admin, "web");
    const auto invite = store.CreateRegistrationInvite(admin, naim::ComputeSha256Hex("user"),
                                                       "2099-01-01 00:00:00");
    user_session = auth.CreateControllerSession(
        store, store.CreateInvitedUser(invite.token_hash, "user").id, "web");
    naim::ServiceAccountRecord account;
    account.id = "sa-1";
    account.name = "client";
    account.token_hash = naim::ComputeSha256Hex("naim_key_client");
    account.scopes_json = R"(["controller:read","planes:write","hostd:write"])";
    account.expires_at = "2099-12-31 23:59:59";
    store.InsertServiceAccount(account);
  }
  ~AdministratorRouteFixture() {
    std::error_code ignored;
    std::filesystem::remove_all(folder_, ignored);
  }

  naim::HttpResponse Call(const std::string& method, const std::string& path,
                          const std::string& session, const nlohmann::json& body = nullptr,
                          std::map<std::string, std::string> headers = {},
                          std::map<std::string, std::string> query = {}) {
    naim::HttpRequest request;
    request.method = method;
    request.path = path;
    request.remote_address = "198.51.100.1";
    request.headers = std::move(headers);
    request.headers["cookie"] = "naim.sid=" + session;
    request.headers.try_emplace("content-type", "application/json");
    request.query_params = std::move(query);
    request.body = body.is_null() ? "" : body.dump();
    const auto response =
        service.TryHandle(db_path, "", naim::controller::RoutedRequest(request));
    Expect(response.has_value(), path + " must be handled");
    return *response;
  }

  void ExpectOnlyAdministrator(const std::string& method, const std::string& path,
                               const nlohmann::json& body = nullptr) {
    const auto ssh = naim::test::OpenSshSession(store, admin, "ssh", "demo");
    Expect(Call(method, path, "", body).status_code == 401, path + " needs a session");
    Expect(Call(method, path, "", body, {{"authorization", "Bearer naim_key_client"}})
                   .status_code == 401,
           path + " refuses an access key");
    Expect(Call(method, path, ssh, body).status_code == 401, path + " refuses an SSH session");
    Expect(Call(method, path, user_session, body).status_code == 403, path + " refuses a user");
    ExpectRefused(Call(method, path, admin_session, body, {{"origin", "https://other.example"}}),
                  "same_origin_json_required", path + " refuses another origin");
    if (method == "POST") {
      ExpectRefused(Call(method, path, admin_session, body, {{"content-type", "text/plain"}}),
                    "same_origin_json_required", path + " needs JSON");
    }
    naim::HttpRequest mcp;
    mcp.method = method;
    mcp.path = path;
    mcp.headers["content-type"] = "application/json";
    mcp.mcp_identity.emplace().owner_user_id = admin;
    ExpectRefused(*service.TryHandle(db_path, "", naim::controller::RoutedRequest(mcp)),
                  "forbidden", path + " refuses an MCP key");
    Expect(Call("PATCH", path, admin_session, body).status_code == 405,
           path + " refuses another method");
  }

 private:
  static void Expect(bool condition, const std::string& message) {
    if (!condition) {
      throw std::runtime_error(message);
    }
  }

  static void ExpectRefused(const naim::HttpResponse& response, const std::string& code,
                            const std::string& message) {
    Expect(response.status_code == 403 &&
               nlohmann::json::parse(response.body).at("error").at("code") == code,
           message + ": " + response.body);
  }

  std::filesystem::path folder_ =
      std::filesystem::temp_directory_path() /
      ("naim-administrator-route-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12));

 public:
  std::string db_path = (folder_ / "controller.sqlite").string();
  naim::ControllerStore store{(std::filesystem::create_directories(folder_), db_path)};
  naim::controller::AuthSupportService auth;
  Service service{auth, naim::test::kDefaultSettings};
  int admin = 0;
  std::string admin_session;
  std::string user_session;
};
