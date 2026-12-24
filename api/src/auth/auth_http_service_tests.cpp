#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/api/auth/auth_http_service.h"
#include "naim/api/auth/auth_http_support.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/controller_http_router.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/api/notifications/email_http.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::McpRequestIdentity;
using naim::controller::AuthHttpService;
using naim::controller::AuthHttpSupport;
using naim::controller::AuthSupportService;
using naim::controller::InteractionHttpService;
using naim::controller::InteractionHttpSupport;
using naim::controller::PendingSshChallenge;
using naim::controller::PendingWebAuthnFlow;

namespace fs = std::filesystem;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadFile(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to read file: " + path.string());
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

void WriteFile(const fs::path &path, const std::string &content) {
  std::ofstream output(path, std::ios::binary);
  if (!output.is_open()) {
    throw std::runtime_error("failed to write file: " + path.string());
  }
  output << content;
  output.close();
  if (!output) {
    throw std::runtime_error("failed to write file: " + path.string());
  }
}

void RunShellOrThrow(const std::string &command, const std::string &error) {
  const int rc = std::system(command.c_str());
  if (rc != 0) {
    throw std::runtime_error(error + " (rc=" + std::to_string(rc) + ")");
  }
}

struct TempDir {
  fs::path path;

  ~TempDir() {
    std::error_code error;
    fs::remove_all(path, error);
  }
};

TempDir MakeTempDir(const std::string &prefix) {
  TempDir dir;
  std::string token = naim::RandomTokenBase64(8);
  for (char &ch : token) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    if (!std::isalnum(byte) && ch != '-' && ch != '_') {
      ch = '_';
    }
  }
  dir.path = fs::temp_directory_path() / (prefix + "-" + token);
  fs::create_directories(dir.path);
  return dir;
}

naim::DesiredState BuildProtectedDesiredState(const std::string &plane_name) {
  json value{
      {"version", 2},
      {"plane_name", plane_name},
      {"plane_mode", "llm"},
      {"protected", true},
      {"model",
       {
           {"source", {{"type", "local"}, {"path", "/models/demo"}}},
           {"materialization",
            {{"mode", "reference"}, {"local_path", "/models/demo"}}},
           {"served_model_name", plane_name + "-model"},
       }},
      {"runtime",
       {{"engine", "llama.cpp"},
        {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"skills",
       {
           {"enabled", true},
           {"factory_skill_ids", json::array()},
       }},
      {"app", {{"enabled", false}}},
  };
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  return naim::DesiredStateV2Renderer::Render(value);
}

naim::DesiredState
BuildSecuredDesiredState(const std::string &plane_name,
                         const std::string &secured_user_id) {
  json value{
      {"version", 2},
      {"plane_name", plane_name},
      {"plane_mode", "llm"},
      {"model",
       {
           {"source", {{"type", "local"}, {"path", "/models/demo"}}},
           {"materialization",
            {{"mode", "reference"}, {"local_path", "/models/demo"}}},
           {"served_model_name", plane_name + "-model"},
       }},
      {"features",
       {{"secured_connection",
         {{"enabled", true}, {"user_ids", json::array({secured_user_id})}}}}},
      {"runtime",
       {{"engine", "llama.cpp"},
        {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"app", {{"enabled", false}}},
  };
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  return naim::DesiredStateV2Renderer::Render(value);
}

std::string ExtractCookieToken(const std::string &set_cookie) {
  const auto prefix = std::string("naim.sid=");
  Expect(set_cookie.rfind(prefix, 0) == 0,
         "Set-Cookie must start with naim.sid=");
  const auto semicolon = set_cookie.find(';', prefix.size());
  const auto token =
      set_cookie.substr(prefix.size(), semicolon == std::string::npos
                                           ? std::string::npos
                                           : semicolon - prefix.size());
  Expect(!token.empty(), "cookie token must not be empty");
  return token;
}

bool LooksLikeUtcApiTimestamp(const std::string &value) {
  return value.size() == std::string("2026-06-08T11:51:48Z").size() &&
         value.at(4) == '-' && value.at(7) == '-' && value.at(10) == 'T' &&
         value.at(13) == ':' && value.at(16) == ':' && value.back() == 'Z';
}

void TestBootstrapRequiresDirectLoopback() {
  const auto temp = MakeTempDir("naim-auth-bootstrap");
  const auto db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();

  AuthSupportService auth_support;
  AuthHttpService service{AuthHttpSupport(auth_support, naim::test::kDefaultSettings)};
  const auto send = [&](const HttpRequest &request) {
    return service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
  };

  HttpRequest direct;
  direct.method = "POST";
  direct.remote_address = "127.0.0.1";
  direct.headers["host"] = "localhost:18080";
  direct.headers["content-type"] = "application/json";
  direct.body = "{}";

  for (const std::string action : {"begin", "finish"}) {
    direct.path = "/api/v1/auth/bootstrap/" + action;
    const auto expect_forbidden = [&](const HttpRequest &request, const std::string &reason) {
      const auto response = send(request);
      Expect(response && response->status_code == 403 &&
                 !response->headers.contains("Set-Cookie"),
             "bootstrap " + action + " must refuse " + reason);
    };

    auto remote = direct;
    remote.remote_address = "203.0.113.10";
    expect_forbidden(remote, "a nonlocal peer");

    auto unknown_peer = direct;
    unknown_peer.remote_address.clear();
    expect_forbidden(unknown_peer, "a missing peer address");

    auto missing_host = direct;
    missing_host.headers.erase("host");
    expect_forbidden(missing_host, "a missing Host");

    auto nonlocal_host = direct;
    nonlocal_host.headers["host"] = "controller.example.test:18080";
    expect_forbidden(nonlocal_host, "a nonlocal Host");

    for (const auto &[name, value] : {
             std::pair{"forwarded", "for=127.0.0.1;host=localhost"},
             std::pair{"x-forwarded-for", "127.0.0.1"},
             std::pair{"x-forwarded-host", "localhost:18080"},
             std::pair{"x-forwarded-proto", "http"},
             std::pair{"X-Forwarded-Port", "18080"},
             std::pair{"X-Real-IP", "127.0.0.1"},
             std::pair{"Via", "1.1 local-proxy"},
         }) {
      auto forwarded = direct;
      forwarded.headers[name] = value;
      expect_forbidden(forwarded, std::string("the ") + name + " header");
    }

    auto ipv6 = direct;
    ipv6.remote_address = "::1";
    ipv6.headers["host"] = "[::1]:18080";
    const auto ipv6_response = send(ipv6);
    Expect(ipv6_response && ipv6_response->status_code == 400,
           "direct IPv6 bootstrap must reach field validation");

    const auto invalid_body = send(direct);
    Expect(invalid_body && invalid_body->status_code == 400,
           "direct local bootstrap " + action + " must reach normal field validation");
  }

  direct.path = "/api/v1/auth/bootstrap/begin";
  direct.body = json{{"username", "local-admin"}}.dump();
  const auto begun = send(direct);
  Expect(begun && begun->status_code == 200,
         "direct local bootstrap begin should accept a fresh controller");
  const auto payload = json::parse(begun->body);
  Expect(!payload.at("flow_id").get<std::string>().empty() &&
             payload.at("options").at("rp").at("id") == "localhost" &&
             store.LoadUsers().empty(),
         "bootstrap begin must return local registration options without creating a user");
  std::cout << "ok: bootstrap-requires-direct-loopback" << '\n';
}

void TestSshVerifyCanIssueCookieOnlySession() {
  auto temp = MakeTempDir("naim-auth-http-tests");
  const auto db_path = temp.path / "controller.sqlite";

  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.ReplaceDesiredState(BuildProtectedDesiredState("maglev"), 1);
  const auto user =
      store.CreateBootstrapAdmin("operator");

  const auto key_path = temp.path / "id_ed25519";
  const auto message_path = temp.path / "message.txt";
  RunShellOrThrow("ssh-keygen -q -t ed25519 -N '' -f '" + key_path.string() +
                      "' >/dev/null 2>/dev/null",
                  "failed to generate ssh test key");
  const auto public_key = ReadFile(key_path.string() + ".pub");

  AuthSupportService auth_support;
  const auto fingerprint =
      auth_support.ComputeSshPublicKeyFingerprint(public_key);
  store.InsertUserSshKey(naim::UserSshKeyRecord{
      0,
      user.id,
      "test-key",
      public_key,
      fingerprint,
      "",
      "",
      "",
  });

  AuthHttpSupport http_support(auth_support, naim::test::kDefaultSettings);
  AuthHttpService service(std::move(http_support));

  HttpRequest challenge_request;
  challenge_request.method = "POST";
  challenge_request.path = "/api/v1/auth/ssh/challenge";
  challenge_request.remote_address = "127.0.0.1";
  challenge_request.body =
      json{
          {"username", user.username},
          {"plane_name", "maglev"},
          {"fingerprint", fingerprint},
      }
          .dump();

  const auto challenge_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(challenge_request));
  Expect(challenge_response.has_value(), "ssh challenge route should respond");
  Expect(challenge_response->status_code == 200,
         "ssh challenge should succeed");
  const auto challenge_payload = json::parse(challenge_response->body);
  const auto challenge_id =
      challenge_payload.at("challenge_id").get<std::string>();
  Expect(LooksLikeUtcApiTimestamp(
             challenge_payload.at("expires_at").get<std::string>()),
         "ssh challenge expires_at should be timezone-aware UTC API timestamp");
  const auto message = challenge_payload.at("message").get<std::string>();
  WriteFile(message_path, message);
  RunShellOrThrow("ssh-keygen -Y sign -f '" + key_path.string() +
                      "' -n naim-plane-auth '" + message_path.string() +
                      "' >/dev/null 2>/dev/null",
                  "failed to sign ssh challenge");
  const auto signature = ReadFile(message_path.string() + ".sig");
  Expect(auth_support.VerifySshDetachedSignature(user.username, public_key,
                                                 message, signature, "naim-plane-auth"),
         "generated ssh signature should verify");

  HttpRequest verify_request;
  verify_request.method = "POST";
  verify_request.path = "/api/v1/auth/ssh/verify";
  verify_request.headers["host"] = "127.0.0.1:18081";
  verify_request.remote_address = "127.0.0.1";
  verify_request.body =
      json{
          {"challenge_id", challenge_id},
          {"signature", signature},
          {"issue_cookie", true},
      }
          .dump();

  const auto verify_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(verify_request));
  Expect(verify_response.has_value(), "ssh verify route should respond");
  Expect(verify_response->status_code == 200, "ssh verify should succeed");
  Expect(verify_response->headers.contains("Set-Cookie"),
         "ssh verify should issue session cookie when requested");
  const auto verify_payload = json::parse(verify_response->body);
  Expect(LooksLikeUtcApiTimestamp(
             verify_payload.at("expires_at").get<std::string>()),
         "ssh verify expires_at should be timezone-aware UTC API timestamp");
  Expect(verify_payload.value("issued_cookie", false),
         "ssh verify should mark issued_cookie in payload");
  Expect(
      !verify_payload.contains("token"),
      "ssh verify should omit token when issue_cookie=true uses safe default");

  const auto session_token =
      ExtractCookieToken(verify_response->headers.at("Set-Cookie"));
  HttpRequest protected_request;
  protected_request.path = "/api/v1/planes/maglev/skills";
  protected_request.headers["cookie"] = "naim.sid=" + session_token;
  const auto authenticated = auth_support.AuthenticatePlaneRequest(
      store, naim::controller::AuthRequestCredentials::From(protected_request), "maglev");
  Expect(authenticated.has_value(),
         "protected-plane auth should accept naim.sid issued by ssh verify");

  std::cout << "ok: ssh-verify-cookie-only-session" << '\n';
}

void TestUserStorageAdminApiAndSecuredChallengeGuards() {
  auto temp = MakeTempDir("naim-user-storage-tests");
  const auto db_path = temp.path / "controller.sqlite";

  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin =
      store.CreateBootstrapAdmin("admin");

  const auto key_path = temp.path / "secured_ed25519";
  RunShellOrThrow("ssh-keygen -q -t ed25519 -N '' -f '" + key_path.string() +
                      "' >/dev/null 2>/dev/null",
                  "failed to generate secured ssh test key");
  const auto public_key = ReadFile(key_path.string() + ".pub");

  AuthSupportService auth_support;
  AuthHttpSupport http_support(auth_support, naim::test::kDefaultSettings);
  AuthHttpService service(std::move(http_support));
  const std::string admin_token =
      auth_support.CreateControllerSession(store, admin.id, "web");

  HttpRequest create_request;
  create_request.method = "POST";
  create_request.path = "/api/v1/user-storage";
  create_request.headers["x-naim-session-token"] = admin_token;
  create_request.body =
      json{
          {"name", "terminal-a"},
          {"public_key", public_key},
      }
          .dump();

  const auto create_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(create_request));
  Expect(create_response.has_value(),
         "user-storage create route should respond");
  Expect(create_response->status_code == 201,
         "user-storage create should succeed");
  const auto created_user = json::parse(create_response->body).at("item");
  const std::string secured_user_id = created_user.at("id").get<std::string>();
  const std::string fingerprint =
      created_user.at("fingerprint").get<std::string>();
  Expect(!secured_user_id.empty(), "user-storage create should return id");
  Expect(!fingerprint.empty(), "user-storage create should return fingerprint");

  HttpRequest list_request;
  list_request.method = "GET";
  list_request.path = "/api/v1/user-storage";
  list_request.headers["x-naim-session-token"] = admin_token;
  list_request.query_params["search"] = "terminal-a";
  const auto list_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(list_request));
  Expect(list_response.has_value(), "user-storage list route should respond");
  Expect(list_response->status_code == 200, "user-storage list should succeed");
  Expect(json::parse(list_response->body).at("items").size() == 1,
         "user-storage search should match created user");

  store.ReplaceDesiredState(
      BuildSecuredDesiredState("secured-plane", secured_user_id), 1);

  HttpRequest insecure_challenge;
  insecure_challenge.method = "POST";
  insecure_challenge.path = "/api/v1/auth/ssh/challenge";
  insecure_challenge.headers["host"] = "public.example";
  insecure_challenge.remote_address = "203.0.113.10";
  insecure_challenge.body =
      json{
          {"name", "terminal-a"},
          {"plane_name", "secured-plane"},
          {"fingerprint", fingerprint},
      }
          .dump();
  const auto insecure_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(insecure_challenge));
  Expect(insecure_response.has_value(),
         "secured challenge route should respond");
  Expect(insecure_response->status_code == 403,
         "secured challenge should reject non-local HTTP transport");

  store.ReplaceDesiredState(
      BuildSecuredDesiredState("secured-plane", "other-user"), 2);
  HttpRequest forbidden_challenge = insecure_challenge;
  forbidden_challenge.headers["x-forwarded-proto"] = "https";
  const auto spoofed_forwarded_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(forbidden_challenge));
  Expect(spoofed_forwarded_response.has_value(),
         "spoofed proxy route should respond");
  Expect(
      spoofed_forwarded_response->status_code == 403,
      "public peers must not bypass transport checks with forwarded headers");
  forbidden_challenge.remote_address = "172.20.0.2";
  const naim::controller::ControlNodeSettings behind_proxy{
      .sign_in = {.trust_proxy_headers = true}};
  const AuthHttpService trusting{AuthHttpSupport(auth_support, behind_proxy)};
  const auto forbidden_response = trusting.HandleRequest(
      db_path.string(), naim::controller::RoutedRequest(forbidden_challenge));
  Expect(forbidden_response.has_value(),
         "secured allowlist route should respond");
  Expect(forbidden_response->status_code == 403,
         "secured challenge should reject users missing from plane allowlist");

  store.ReplaceDesiredState(
      BuildSecuredDesiredState("secured-plane", secured_user_id), 3);
  const auto accepted_response = trusting.HandleRequest(
      db_path.string(), naim::controller::RoutedRequest(forbidden_challenge));
  Expect(accepted_response.has_value(),
         "secured accepted route should respond");
  Expect(
      accepted_response->status_code == 200,
      "secured challenge should accept HTTPS and selected User Storage user");
  Expect(LooksLikeUtcApiTimestamp(json::parse(accepted_response->body)
                                      .at("expires_at")
                                      .get<std::string>()),
         "secured ssh challenge expires_at should be timezone-aware UTC API "
         "timestamp");

  HttpRequest fingerprint_only_challenge = forbidden_challenge;
  fingerprint_only_challenge.body =
      json{
          {"plane_name", "secured-plane"},
          {"fingerprint", fingerprint},
      }
          .dump();
  const auto fingerprint_only_response = trusting.HandleRequest(
      db_path.string(), naim::controller::RoutedRequest(fingerprint_only_challenge));
  Expect(fingerprint_only_response.has_value(),
         "fingerprint-only challenge should respond");
  Expect(fingerprint_only_response->status_code == 200,
         "secured challenge should accept fingerprint without username");
  Expect(
      store.LoadSecuredConnectionAuthLog("secured-plane", secured_user_id, 10)
              .size() >= 2,
      "secured challenge attempts should be audit logged");

  std::cout << "ok: user-storage-secured-challenge-guards" << '\n';
}

void TestServiceAccountStatusIsOwnActiveMetadataOnly() {
  auto temp = MakeTempDir("naim-service-account-status-tests");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin =
      store.CreateBootstrapAdmin("admin");
  AuthSupportService auth_support;
  AuthHttpService service{AuthHttpSupport(auth_support, naim::test::kDefaultSettings)};
  const auto insert = [&](const std::string &id, const std::string &token,
                           const std::string &expires) {
    naim::ServiceAccountRecord account;
    account.id = id;
    account.name = id;
    account.token_hash = naim::ComputeSha256Hex(token);
    account.owner_user_id = admin.id;
    account.plane_name = "status-plane";
    account.scopes_json = R"(["plane:access","subject:access"])";
    account.expires_at = expires;
    account.created_at = "2026-01-01 00:00:00";
    store.InsertServiceAccount(account);
  };
  const std::string token = "naim_sa_synthetic_status_owner";
  insert("status-owner", token, "2099-01-01 00:00:00");
  insert("status-foreign", "naim_sa_synthetic_foreign", "2099-01-01 00:00:00");
  insert("status-expired", "naim_sa_synthetic_expired", "2000-01-01 00:00:00");
  insert("status-revoked", "naim_sa_synthetic_revoked", "2099-01-01 00:00:00");
  store.RevokeServiceAccount("status-revoked", "2026-01-01 00:00:00");

  HttpRequest request;
  request.method = "GET";
  request.path = "/api/v1/auth/service-account/status";
  request.headers["authorization"] = "bEaReR " + token;
  const auto response = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request));
  Expect(response.has_value() && response->status_code == 200,
         "own active service account status should be available");
  const auto payload = json::parse(response->body);
  const auto &account = payload.at("service_account");
  Expect(payload.size() == 1 && account.size() == 4 &&
             account.at("id") == "status-owner" &&
             account.at("plane_name") == "status-plane" &&
             account.at("scopes") == json::array({"plane:access", "subject:access"}) &&
             account.at("expires_at").is_string(),
         "service status must return only its own authority metadata");
  Expect(response->headers.at("Cache-Control") == "no-store" &&
             response->body.find(token) == std::string::npos &&
             response->body.find(naim::ComputeSha256Hex(token)) == std::string::npos &&
             response->body.find("status-foreign") == std::string::npos,
         "service status must not disclose credentials or other accounts");
  Expect(store.LoadServiceAccountById("status-owner")->last_used_at.empty(),
         "service status must not mutate the account");
  for (const auto &denied_token :
       {"naim_sa_missing", "naim_sa_synthetic_expired", "naim_sa_synthetic_revoked"}) {
    request.headers["authorization"] = std::string("Bearer ") + denied_token;
    Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 401,
           "unknown, expired and revoked service accounts must fail");
  }
  const auto user_token = auth_support.CreateControllerSession(store, admin.id, "web");
  request.headers["authorization"] = "Bearer " + user_token;
  Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 401,
         "user sessions must not become service account introspection");
  request.headers.clear();
  request.headers["cookie"] = "naim.sid=" + user_token;
  request.headers["x-naim-session-token"] = token;
  Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 401,
         "service status must not fall back to cookies or legacy headers");
  request.headers.clear();
  request.headers["authorization"] = "Bearer " + token;
  request.query_params["account_id"] = "status-foreign";
  Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 400,
         "service status must not accept an account selector");
  request.query_params.clear();
  request.body = "{}";
  Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 400,
         "service status must not accept a request body");
  request.body.clear();
  request.method = "POST";
  Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 405,
         "service status must not accept a mutating method");
  request.method = "GET";
  request.path = "/api/v1/auth/me";
  request.headers["authorization"] = "Bearer " + user_token;
  Expect(service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(request))->status_code == 200,
         "ordinary user session status must still work");
  std::cout << "ok: service-account-own-status" << '\n';
}

void TestSubjectSyncIdentityAdmission() {
  auto temp = MakeTempDir("naim-subject-sync-identity-tests");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("admin");
  const std::string plane = "identity-plane";
  store.ReplaceDesiredState(BuildProtectedDesiredState(plane), 1);
  naim::ServiceAccountRecord account;
  account.id = "identity-account";
  account.name = account.id;
  account.owner_user_id = admin.id;
  account.plane_name = plane;
  account.scopes_json = R"(["plane:access","subject:access","knowledge:read","knowledge:write"])";
  account.expires_at = "2099-01-01 00:00:00";
  account.created_at = "2026-01-01 00:00:00";
  const std::string token = "naim_sa_synthetic_sync_identity";
  account.token_hash = naim::ComputeSha256Hex(token);
  store.InsertServiceAccount(account);
  AuthSupportService auth;
  naim::controller::ControllerRuntimeSupportService runtime;
  naim::controller::DesiredStatePolicyService policy;
  naim::controller::InteractionRuntimeSupportService interaction_runtime;
  InteractionHttpService interaction{InteractionHttpSupport(runtime, policy, interaction_runtime,
                                                            naim::test::kDefaultSettings.control)};
  naim::controller::ControllerHealthService health;
  naim::controller::ControllerHttpRouter::Deps deps;
  deps.build_json_response = [](int status, const json& payload,
                                const std::map<std::string, std::string>& headers) {
    HttpResponse response;
    response.status_code = status;
    response.content_type = "application/json";
    response.body = payload.dump();
    response.headers = headers;
    return response;
  };
  naim::controller::ControllerHttpRouter router(
      db_path.string(), temp.path.string(), false,
      auth, interaction, health, {}, {}, naim::test::kDefaultSettings, std::move(deps));
  const auto identity = [&](const std::string& service) {
    return json{{"plane_name", plane}, {"service_account_id", service},
                {"subject_handle", "external_subject:" + service + ":" +
                     naim::ComputeSha256Hex(plane + ":" + service + ":alice")}};
  };
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes/" + plane + "/knowledge-vault/client-sync/push";
  request.headers["authorization"] = "Bearer " + token;
  request.headers["x-naim-subject-id"] = "alice";
  const json valid{{"protocol_version", 2}, {"writes", json::array()},
                   {"expected_sync_identity", identity(account.id)}};
  request.body = valid.dump();
  Expect(router.HandleRequest(request).status_code == 404,
         "a matching identity must reach the unavailable vault instead of an identity refusal");
  for (const auto* field : {"plane_name", "service_account_id", "subject_handle"}) {
    auto changed = valid;
    changed["expected_sync_identity"][field] = "another-namespace";
    request.body = changed.dump();
    const auto response = router.HandleRequest(request);
    Expect(response.status_code == 409 &&
               json::parse(response.body).at("status") == "sync_identity_changed",
           "a changed namespace must be rejected before the vault proxy");
  }
  request.body = json{{"protocol_version", 2}, {"writes", json::array()}}.dump();
  Expect(router.HandleRequest(request).status_code == 409,
         "a missing identity must not admit a private write");
  request.body = json{{"protocol_version", 1}, {"expected_sync_identity", identity(account.id)}}.dump();
  Expect(router.HandleRequest(request).status_code == 400,
         "an old private protocol must be refused");
  request.body = valid.dump();
  request.headers["x-naim-subject-id"] = "bob";
  Expect(router.HandleRequest(request).status_code == 409,
         "a changed external subject must not reuse another subject's expected identity");
  request.headers["x-naim-subject-id"] = "alice";
  request.path = "/api/v1/planes/" + plane + "/knowledge-vault/client-sync/export";
  auto export_payload = valid;
  export_payload.erase("writes");
  request.body = export_payload.dump();
  Expect(router.HandleRequest(request).status_code == 404,
         "a matching export identity must reach the unavailable vault");
  export_payload.erase("expected_sync_identity");
  request.body = export_payload.dump();
  Expect(router.HandleRequest(request).status_code == 409,
         "an export without its expected namespace must not reach the vault");
  request.path = "/api/v1/planes/" + plane + "/knowledge-vault/client-sync/push";
  const std::string replacement = "naim_sa_synthetic_sync_rotated";
  account.token_hash = naim::ComputeSha256Hex(replacement);
  store.UpsertServiceAccount(account);
  request.body = valid.dump();
  Expect(router.HandleRequest(request).status_code == 401,
         "a replaced key must not remain authenticated");
  request.headers["authorization"] = "Bearer " + replacement;
  Expect(router.HandleRequest(request).status_code == 404,
         "a rotated key for the same account must retain its identity");
  account.id = "other-identity-account";
  account.name = account.id;
  account.token_hash = naim::ComputeSha256Hex("naim_sa_synthetic_sync_other_account");
  store.InsertServiceAccount(account);
  request.headers["authorization"] = "Bearer naim_sa_synthetic_sync_other_account";
  Expect(router.HandleRequest(request).status_code == 409,
         "another valid account must not accept the first account's queued identity");
}

void TestPlaneServiceSessionIsScopedAndAccepted() {
  auto temp = MakeTempDir("naim-plane-service-session-tests");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin =
      store.CreateBootstrapAdmin("admin");

  naim::AuthSessionRecord service_session;
  service_session.token_hash = naim::ComputeSha256Hex("plane-service-token");
  service_session.user_id = admin.id;
  service_session.session_kind = "service";
  service_session.plane_name = "lt-cypher-ai";
  service_session.expires_at = "2099-01-01 00:00:00";
  service_session.last_used_at = "2026-07-11 00:00:00";
  store.InsertAuthSession(service_session);

  AuthSupportService auth_support;
  HttpRequest request;
  request.path = "/api/v1/planes/lt-cypher-ai/knowledge-vault/blocks";
  request.headers["x-naim-session-token"] = "plane-service-token";
  const auto authenticated = auth_support.AuthenticatePlaneRequest(
      store, naim::controller::AuthRequestCredentials::From(request), "lt-cypher-ai");
  Expect(authenticated.has_value(),
         "plane service session should authenticate");
  Expect(authenticated->second.session_kind == "service" &&
             authenticated->second.plane_name == "lt-cypher-ai",
         "plane service session should preserve service scope");
  Expect(
      !auth_support
           .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), "another-plane")
           .has_value(),
      "plane service session must not authenticate a different plane");
}

void TestServiceAccountsAreHashedScopedAndRotatable() {
  auto temp = MakeTempDir("naim-service-account-tests");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin =
      store.CreateBootstrapAdmin("admin");
  AuthSupportService auth_support;
  AuthHttpService service{AuthHttpSupport(auth_support, naim::test::kDefaultSettings)};
  const auto admin_token =
      auth_support.CreateControllerSession(store, admin.id, "web");

  HttpRequest create;
  create.method = "POST";
  create.path = "/api/v1/auth/service-accounts";
  create.headers["x-naim-session-token"] = admin_token;
  create.body =
      json{{"name", "sentinel-runtime:a1"},
           {"plane_name", "sentinel-analysis"},
           {"scopes", json::array({"plane:access", "subject:access", "knowledge:read",
                                    "knowledge:write", "knowledge:delete"})}}
          .dump();
  const auto created_response = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(create));
  Expect(created_response.has_value() && created_response->status_code == 201,
         "service account creation should succeed");
  const auto created = json::parse(created_response->body);
  const auto id = created.at("id").get<std::string>();
  const auto token = created.at("token").get<std::string>();
  Expect(token.rfind("naim_key_", 0) == 0,
         "service token should have an explicit prefix");
  const auto stored = store.LoadServiceAccountById(id);
  Expect(stored.has_value() &&
             stored->token_hash == naim::ComputeSha256Hex(token),
         "only the service token hash should be persisted");
  Expect(stored.has_value() && stored->scopes_json.find("knowledge:delete") != std::string::npos,
         "maintenance service accounts should retain the scoped delete capability");
  Expect(stored.has_value() && stored->scopes_json.find("subject:access") != std::string::npos &&
             stored->scopes_json.find("knowledge:read") != std::string::npos,
         "external subject service accounts should retain read and subject scopes");
  Expect(!created.dump().contains(stored->token_hash),
         "service token hash should not leak");

  auto managed_create = create;
  managed_create.body = json{{"name", "managed-analysis"},
      {"plane_name", "sentinel-analysis"},
      {"scopes", json::array({"agents:invoke", "policies:read", "plane:access"})}}.dump();
  const auto managed_response = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(managed_create));
  Expect(managed_response && managed_response->status_code == 201,
         "Managed role scope registration failed");
  const auto managed_token = json::parse(managed_response->body).at("token").get<std::string>();
  HttpRequest managed_request;
  managed_request.method = "POST";
  managed_request.path = "/api/v1/planes/sentinel-analysis/agents/analysis/invoke";
  managed_request.headers["authorization"] = "Bearer " + managed_token;
  Expect(auth_support.AuthenticatePlaneServiceAccount(store, naim::controller::AuthRequestCredentials::From(managed_request),
             "sentinel-analysis", "agents:invoke").has_value(),
         "Managed scope did not authenticate its exact plane");
  Expect(!auth_support.AuthenticatePlaneServiceAccount(store, naim::controller::AuthRequestCredentials::From(managed_request),
             "other-plane", "agents:invoke").has_value(),
         "Managed scope crossed a plane boundary");
  Expect(!auth_support.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(managed_request),
             "sentinel-analysis").has_value(),
         "A managed credential bypassed the role boundary through plane:access");
  Expect(!auth_support.AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(managed_request),
             "agents:invoke").has_value(),
         "A managed plane credential gained Controller-wide authority");

  HttpRequest create_archive_reader = create;
  create_archive_reader.body =
      json{{"name", "knowledge-archive-reader"},
           {"scopes", json::array({"knowledge:archive:read"})}}.dump();
  const auto archive_reader_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(create_archive_reader));
  Expect(archive_reader_response.has_value() &&
             archive_reader_response->status_code == 201,
         "administrator should be able to issue a scoped archive reader");

  HttpRequest plane_request;
  plane_request.path =
      "/api/v1/planes/sentinel-analysis/knowledge-vault/blocks";
  plane_request.headers["authorization"] = "Bearer " + token;
  const auto plane_authentication =
      auth_support.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(plane_request),
                                                     "sentinel-analysis");
  Expect(plane_authentication.has_value(),
         "scoped service account should authenticate its plane");
  Expect(plane_authentication->second.principal_id == id,
         "service authentication should preserve the stable account id");
  Expect(!auth_support
              .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(plane_request),
                                                 "another-plane")
              .has_value(),
         "service account must not cross plane scope");
  HttpRequest controller_request;
  controller_request.path = "/api/v1/state";
  controller_request.headers["authorization"] = "Bearer " + token;
  Expect(!auth_support
              .AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(controller_request),
                                                    "controller:read")
              .has_value(),
         "plane-scoped service account must not access controller APIs");

  const std::string installer_token = "naim_sa_installer-test-token";
  naim::ServiceAccountRecord installer;
  installer.id = "sa-installer-test";
  installer.name = "sentinel-installer";
  installer.token_hash = naim::ComputeSha256Hex(installer_token);
  installer.scopes_json =
      json::array({"controller:read", "skills:write", "service-accounts:write"}).dump();
  installer.expires_at = "2099-12-31 23:59:59";
  store.InsertServiceAccount(installer);
  controller_request.headers["authorization"] = "Bearer " + installer_token;
  Expect(auth_support
             .AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(controller_request),
                                                   "controller:read")
             .has_value(),
         "unscoped service account should authenticate an allowed controller "
         "operation");
  Expect(!auth_support
              .AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(controller_request),
                                                    "planes:write")
              .has_value(),
         "controller service account must not exceed its scopes");
  Expect(!auth_support
              .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(controller_request),
                                                 "sentinel-analysis")
              .has_value(),
         "controller-only service account must not access protected planes");

  auto delegated = create;
  delegated.headers.erase("x-naim-session-token");
  delegated.headers["authorization"] = "Bearer " + installer_token;
  for (const bool ensure : {false, true}) {
    const std::string name = ensure ? "sentinel-runtime:a1" : "sentinel-runtime:a2";
    delegated.body = json{{"name", name}, {"scopes", {"plane:access"}}, {"ensure", ensure}}.dump();
    const auto denied =
        service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(delegated));
    Expect(denied && denied->status_code == 403 && !json::parse(denied->body).contains("token"),
           "a service key must not issue or replace credentials");
  }
  const auto unchanged = store.LoadServiceAccountByName("sentinel-runtime:a1");
  Expect(!store.LoadServiceAccountByName("sentinel-runtime:a2") && unchanged &&
             unchanged->id == id && unchanged->token_hash == stored->token_hash &&
             unchanged->scopes_json == stored->scopes_json &&
             unchanged->plane_name == stored->plane_name,
         "denied issuance must leave all credentials unchanged");

  HttpRequest rotate;
  rotate.method = "POST";
  rotate.path = "/api/v1/auth/service-accounts/" + id + "/rotate";
  rotate.headers["x-naim-session-token"] = admin_token;
  const auto rotated_response = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(rotate));
  Expect(rotated_response.has_value() && rotated_response->status_code == 200,
         "service account rotation should succeed");
  const auto rotated = json::parse(rotated_response->body);
  const auto replacement = rotated.at("token").get<std::string>();
  Expect(replacement != token, "rotation should issue a different token");
  Expect(!auth_support
              .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(plane_request),
                                                 "sentinel-analysis")
              .has_value(),
         "rotation should invalidate the old token immediately");
  plane_request.headers["authorization"] = "Bearer " + replacement;
  Expect(auth_support
             .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(plane_request),
                                                "sentinel-analysis")
             .has_value(),
         "replacement token should authenticate");

  HttpRequest revoke;
  revoke.method = "DELETE";
  revoke.path = "/api/v1/auth/service-accounts/" + id;
  revoke.headers["x-naim-session-token"] = admin_token;
  const auto revoked = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(revoke));
  Expect(revoked.has_value() && revoked->status_code == 200,
         "service account revocation should succeed");
  Expect(!auth_support
              .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(plane_request),
                                                 "sentinel-analysis")
              .has_value(),
         "revoked service account should stop authenticating");

  const std::string ensured_token = "naim_sa_ensured-test-token";
  auto ensured = *store.LoadServiceAccountById(id);
  ensured.id = "ignored-on-name-conflict";
  ensured.token_hash = naim::ComputeSha256Hex(ensured_token);
  ensured.scopes_json = json::array({"plane:access", "skills:write"}).dump();
  ensured.expires_at = "2099-12-31 23:59:59";
  store.UpsertServiceAccount(ensured);
  const auto reactivated =
      store.LoadServiceAccountByName("sentinel-runtime:a1");
  Expect(reactivated.has_value() && reactivated->id == id &&
             reactivated->revoked_at.empty(),
         "idempotent service-account ensure should preserve identity and clear "
         "revocation");
  plane_request.headers["authorization"] = "Bearer " + ensured_token;
  Expect(
      auth_support
          .AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(plane_request),
                                             "sentinel-analysis")
          .has_value(),
      "ensured service account should authenticate with its replacement token");
}

void TestInstallationGrantExchangeIsBoundEncryptedAndAudited() {
  auto temp = MakeTempDir("naim-installation-grant-tests");
  const auto db_path = temp.path / "controller.sqlite";
  const auto private_key_path = temp.path / "installation-private.pem";
  const auto public_key_path = temp.path / "installation-public.pem";
  RunShellOrThrow(
      "openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out '" +
          private_key_path.string() + "' >/dev/null 2>/dev/null",
      "failed to generate installation RSA private key");
  RunShellOrThrow("openssl pkey -in '" + private_key_path.string() +
                      "' -pubout -out '" + public_key_path.string() +
                      "' >/dev/null 2>/dev/null",
                  "failed to derive installation RSA public key");

  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin =
      store.CreateBootstrapAdmin("admin");
  AuthSupportService auth_support;
  AuthHttpService service{AuthHttpSupport(auth_support, naim::test::kDefaultSettings)};
  const auto admin_token =
      auth_support.CreateControllerSession(store, admin.id, "web");
  const std::string fingerprint(64, 'a');
  const json accounts = json::array(
      {{{"name", "sentinel-bootstrap"},
        {"scopes", json::array({"installation:reconcile"})}},
       {{"name", "sentinel-deployer"},
        {"scopes", json::array({"controller:read", "model-library:write",
                                 "planes:write", "hostd:write",
                                 "skills:write"})}},
       {{"name", "sentinel-runtime"},
        {"plane_name", "sentinel-analysis"},
        {"scopes", json::array({"plane:access"})}},
       {{"name", "sentinel-brain"},
        {"plane_name", "sentinel-analysis"},
        {"scopes", json::array({"plane:access", "knowledge:write"})}}});

  HttpRequest create;
  create.method = "POST";
  create.path = "/api/v1/auth/installation-grants";
  create.remote_address = "127.0.0.1";
  create.headers["x-naim-session-token"] = admin_token;
  create.body = json{{"plan_fingerprint", fingerprint},
                     {"node_public_key_pem", ReadFile(public_key_path)},
                     {"expires_in_seconds", 3600},
                     {"accounts", accounts}}
                    .dump();
  const auto created_response = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(create));
  Expect(created_response.has_value() && created_response->status_code == 201,
         "installation grant creation should succeed");
  const auto created = json::parse(created_response->body);
  const auto grant_id = created.at("id").get<std::string>();
  const auto grant_token = created.at("token").get<std::string>();
  Expect(grant_token.rfind("naim_ig_", 0) == 0 &&
             created.value("token_visible_once", false),
         "installation grant token should be returned exactly at creation");
  const auto stored_grant = store.LoadInstallationGrantById(grant_id);
  Expect(stored_grant.has_value() &&
             stored_grant->token_hash == naim::ComputeSha256Hex(grant_token) &&
             stored_grant->token_hash != grant_token,
         "only the installation grant token hash should be persisted");

  HttpRequest mismatched_exchange;
  mismatched_exchange.method = "POST";
  mismatched_exchange.path = "/api/v1/auth/installation-grants/exchange";
  mismatched_exchange.headers["authorization"] = "Bearer " + grant_token;
  mismatched_exchange.body =
      json{{"plan_fingerprint", std::string(64, 'b')},
           {"exchange_id", "exchange-1"}}
          .dump();
  const auto mismatch =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(mismatched_exchange));
  Expect(mismatch.has_value() && mismatch->status_code == 409,
         "installation exchange should reject a different plan fingerprint");

  HttpRequest exchange = mismatched_exchange;
  exchange.remote_address = "10.87.0.2";
  exchange.body = json{{"plan_fingerprint", fingerprint},
                       {"exchange_id", "exchange-1"}}
                      .dump();
  const auto exchange_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(exchange));
  Expect(exchange_response.has_value() && exchange_response->status_code == 200,
         "installation grant exchange should succeed");
  const auto exchanged = json::parse(exchange_response->body);
  Expect(!exchange_response->body.contains("naim_key_"),
         "service tokens must not appear outside the encrypted envelope");
  const auto envelope_json = exchanged.at("envelope");
  const naim::PublicKeyEncryptedEnvelope envelope{
      envelope_json.at("algorithm").get<std::string>(),
      envelope_json.at("wrapped_key").get<std::string>(),
      envelope_json.at("nonce").get<std::string>(),
      envelope_json.at("ciphertext").get<std::string>(),
      envelope_json.at("tag").get<std::string>(),
  };
  const auto credentials = json::parse(naim::DecryptWithRsaPrivateKeyPem(
      envelope, ReadFile(private_key_path),
      exchanged.at("aad").get<std::string>()));
  Expect(credentials.at("schema") == "naim.installation-credentials.v1" &&
             credentials.at("grant_id") == grant_id &&
             credentials.at("plan_fingerprint") == fingerprint &&
             credentials.at("accounts").size() == 4,
         "decrypted installation credentials should preserve grant binding");
  for (const auto &account : credentials.at("accounts")) {
    Expect(account.at("token").get<std::string>().rfind("naim_key_", 0) == 0,
           "each reconciled account should include a service token");
  }
  const auto deployer = store.LoadServiceAccountByName("sentinel-deployer");
  const auto deployer_scopes =
      deployer.has_value() ? json::parse(deployer->scopes_json) : json::array();
  Expect(deployer.has_value() &&
             std::find(deployer_scopes.begin(), deployer_scopes.end(),
                       "service-accounts:write") == deployer_scopes.end(),
         "deployer account must not receive service-account administration");

  const auto retry = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(exchange));
  Expect(retry.has_value() && retry->status_code == 200 &&
             retry->body == exchange_response->body,
         "retrying the same exchange id should return the durable envelope");
  HttpRequest conflicting_exchange = exchange;
  conflicting_exchange.body = json{{"plan_fingerprint", fingerprint},
                                   {"exchange_id", "exchange-2"}}
                                  .dump();
  const auto conflict =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(conflicting_exchange));
  Expect(conflict.has_value() && conflict->status_code == 409,
         "a grant must reject a second exchange identity");

  HttpRequest acknowledge;
  acknowledge.method = "POST";
  acknowledge.path =
      "/api/v1/auth/installation-grants/" + grant_id + "/ack";
  acknowledge.headers["authorization"] = "Bearer " + grant_token;
  acknowledge.body =
      json{{"receipt", credentials.at("receipt").get<std::string>()}}.dump();
  const auto acknowledged =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(acknowledge));
  Expect(acknowledged.has_value() && acknowledged->status_code == 200,
         "installation receipt acknowledgement should succeed");
  const auto terminal_grant = store.LoadInstallationGrantById(grant_id);
  Expect(terminal_grant.has_value() &&
             !terminal_grant->acknowledged_at.empty() &&
             terminal_grant->response_envelope_json.empty(),
         "acknowledgement should erase the durable credential envelope");
  const auto bootstrap =
      store.LoadServiceAccountByName("sentinel-bootstrap");
  Expect(bootstrap.has_value() && !bootstrap->revoked_at.empty(),
         "acknowledgement should revoke the temporary bootstrap account");
  const auto exchange_after_ack =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(exchange));
  Expect(exchange_after_ack.has_value() && exchange_after_ack->status_code == 403,
         "acknowledged grant should no longer be exchangeable");

  HttpRequest audit;
  audit.method = "GET";
  audit.path = "/api/v1/auth/installation-grants/audit";
  audit.headers["x-naim-session-token"] = admin_token;
  const auto audit_response = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(audit));
  Expect(audit_response.has_value() && audit_response->status_code == 200 &&
             json::parse(audit_response->body).at("items").size() >= 3,
         "installation grant lifecycle should be visible in the audit API");

  HttpRequest create_revocable = create;
  create_revocable.body = json{{"plan_fingerprint", std::string(64, 'c')},
                               {"node_public_key_pem", ReadFile(public_key_path)},
                               {"expires_in_seconds", 3600},
                               {"accounts", accounts}}
                              .dump();
  const auto revocable_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(create_revocable));
  const auto revocable = json::parse(revocable_response->body);
  HttpRequest revoke;
  revoke.method = "DELETE";
  revoke.path = "/api/v1/auth/installation-grants/" +
                revocable.at("id").get<std::string>();
  revoke.headers["x-naim-session-token"] = admin_token;
  const auto revoked = service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(revoke));
  Expect(revoked.has_value() && revoked->status_code == 200,
         "an administrator should be able to revoke an unused grant");

  naim::InstallationGrantRecord expired;
  expired.id = "ig-expired";
  expired.token_hash = naim::ComputeSha256Hex("expired-token");
  expired.plan_fingerprint = std::string(64, 'd');
  expired.node_public_key_pem = ReadFile(public_key_path);
  expired.node_key_fingerprint =
      naim::ComputeSha256Hex(expired.node_public_key_pem);
  expired.account_manifest_json = accounts.dump();
  expired.expires_at = "2000-01-01 00:00:00";
  store.InsertInstallationGrant(expired);
  HttpRequest expired_exchange = exchange;
  expired_exchange.headers["authorization"] = "Bearer expired-token";
  expired_exchange.body =
      json{{"plan_fingerprint", expired.plan_fingerprint},
           {"exchange_id", "expired-exchange"}}
          .dump();
  const auto expired_response =
      service.HandleRequest(db_path.string(), naim::controller::RoutedRequest(expired_exchange));
  Expect(expired_response.has_value() && expired_response->status_code == 403,
         "expired installation grants must fail closed");

  std::cout << "ok: installation-grant-encrypted-lifecycle" << '\n';
}

void TestPendingAuthFlowCapacityIsBounded() {
  AuthSupportService support;
  for (int index = 0; index < 1025; ++index) {
    PendingWebAuthnFlow flow;
    flow.flow_id = "web-flow-" + std::to_string(index);
    flow.expires_at = index == 0 ? "2000-01-01 00:00:00" : "2099-01-01 00:00:00";
    support.SavePendingWebAuthnFlow(flow);

    PendingSshChallenge challenge;
    challenge.challenge_id = "ssh-flow-" + std::to_string(index);
    challenge.expires_at = flow.expires_at;
    support.SavePendingSshChallenge(challenge);
  }

  Expect(
      !support.LoadPendingWebAuthnFlow("web-flow-0").has_value() &&
          support.LoadPendingWebAuthnFlow("web-flow-1024").has_value(),
      "pending WebAuthn flows should evict the earliest expiry at capacity");
  Expect(
      !support.LoadPendingSshChallenge("ssh-flow-0").has_value() &&
          support.LoadPendingSshChallenge("ssh-flow-1024").has_value(),
      "pending SSH challenges should evict the earliest expiry at capacity");
  std::cout << "ok: bounded-pending-auth-flows" << '\n';
}

void TestPersonalEmailSessionAndOriginGuards() {
  auto temp=MakeTempDir("naim-email-http"); const auto db=temp.path/"controller.sqlite";
  naim::ControllerStore store(db.string()); store.Initialize();
  const auto admin=store.CreateBootstrapAdmin("admin");
  naim::AuthSessionRecord session;session.token_hash=naim::ComputeSha256Hex("email-web-token");session.user_id=admin.id;session.session_kind="web";session.expires_at="2099-01-01 00:00:00";store.InsertAuthSession(session);
  AuthSupportService auth;HttpRequest request;request.path="/api/v1/me/notifications/email";request.method="GET";
  auto result=naim::controller::HandleEmailRequest(db.string(),auth, naim::test::kDefaultSettings,naim::controller::RoutedRequest(request));Expect(result&&result->status_code==401,"email requires login");
  request.headers["cookie"]="naim.sid=email-web-token";request.method="PUT";request.headers["content-type"]="application/json";request.headers["host"]="naim.example";request.headers["origin"]="https://untrusted.example";request.body=R"({"email":"one@example.com","user_id":999})";
  result=naim::controller::HandleEmailRequest(db.string(),auth, naim::test::kDefaultSettings,naim::controller::RoutedRequest(request));Expect(result&&result->status_code==403,"email rejects cross-origin writes");
  request.headers["origin"]="https://naim.example";result=naim::controller::HandleEmailRequest(db.string(),auth, naim::test::kDefaultSettings,naim::controller::RoutedRequest(request));Expect(result&&result->status_code==200&&json::parse(result->body).value("enabled",false),"first personal email save enables delivery");
  session.token_hash=naim::ComputeSha256Hex("email-service-token");session.session_kind="service";store.InsertAuthSession(session);request.headers["cookie"]="naim.sid=email-service-token";request.method="GET";result=naim::controller::HandleEmailRequest(db.string(),auth, naim::test::kDefaultSettings,naim::controller::RoutedRequest(request));Expect(result&&result->status_code!=200,"service session cannot manage personal email");
  // An MCP key reads the email settings of its owner, but it does not change them.
  request.headers.erase("cookie");
  request.mcp_identity = McpRequestIdentity{admin.id, "key", true};
  result = naim::controller::HandleEmailRequest(db.string(), auth, naim::test::kDefaultSettings,
                                                naim::controller::RoutedRequest(request));
  Expect(result && result->status_code == 200 &&
             json::parse(result->body).at("email") == "one@example.com",
         "an MCP key reads the email settings of its owner");
  request.mcp_identity = McpRequestIdentity{admin.id, "key", false};
  request.method = "PUT";
  request.body = R"({"email":"other@example.com"})";
  result = naim::controller::HandleEmailRequest(db.string(), auth, naim::test::kDefaultSettings,
                                                naim::controller::RoutedRequest(request));
  Expect(result && result->status_code != 200, "an MCP key cannot change the email settings");
}

void TestOperatorRoutesRequireAccess() {
  auto temp = MakeTempDir("naim-operator-route-access");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("admin");
  store.CreateRegistrationInvite(admin.id, "invite-reader", "2099-01-01 00:00:00");
  const auto reader =
      store.CreateInvitedUser("invite-reader", "reader");
  const auto add_session = [&](const std::string &token, int user_id) {
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex(token);
    session.user_id = user_id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
  };
  add_session("admin-web", admin.id);
  add_session("reader-web", reader.id);
  const auto add_account = [&](const std::string &token, const std::string &scopes,
                               int owner_user_id) {
    naim::ServiceAccountRecord account;
    account.id = token;
    account.name = token;
    account.token_hash = naim::ComputeSha256Hex(token);
    account.owner_user_id = owner_user_id;
    account.scopes_json = scopes;
    account.expires_at = "2099-01-01 00:00:00";
    account.created_at = "2026-01-01 00:00:00";
    store.InsertServiceAccount(account);
  };
  add_account("naim_sa_reader", R"(["controller:read"])", admin.id);
  add_account("naim_sa_deployer", R"(["controller:read","hostd:write"])", admin.id);
  // A key cannot exceed the current role of its owner.
  add_account("naim_key_reader_owned", R"(["controller:read","hostd:write"])",
              reader.id);

  AuthSupportService auth;
  naim::controller::ControllerRuntimeSupportService runtime;
  naim::controller::DesiredStatePolicyService policy;
  naim::controller::InteractionRuntimeSupportService interaction_runtime;
  InteractionHttpService interaction{InteractionHttpSupport(runtime, policy, interaction_runtime,
                                                            naim::test::kDefaultSettings.control)};
  naim::controller::ControllerHealthService health;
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
  // No route handlers: a request that passes the access check ends in 404.
  naim::controller::ControllerHttpRouter router(
      db_path.string(), temp.path.string(), false, auth,
      interaction, health, {}, {}, naim::test::kDefaultSettings, std::move(deps));
  const auto status = [&](const std::string &method, const std::string &path,
                          const std::string &credential) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    if (credential.starts_with("naim_sa_") || credential.starts_with("naim_key_")) {
      request.headers["authorization"] = "Bearer " + credential;
    } else if (!credential.empty()) {
      request.headers["cookie"] = "naim.sid=" + credential;
    }
    return router.HandleRequest(request).status_code;
  };

  for (const auto *path : {"/api/v1/hostd/hosts", "/api/v1/hostd/peer-links"}) {
    Expect(status("GET", path, "") == 401, std::string(path) + " needs a login");
    Expect(status("GET", path, "reader-web") == 404,
           std::string(path) + " is readable for a signed-in user");
  }
  for (const auto *path : {"/api/v1/hostd/hosts", "/api/v1/hostd/hosts/n1/rotate-key",
                           "/api/v1/hostd/hosts/n1/revoke",
                           "/api/v1/hostd/hosts/n1/reset-onboarding"}) {
    Expect(status("POST", path, "") == 401, std::string(path) + " needs a login");
    Expect(status("POST", path, "reader-web") == 403,
           std::string(path) + " needs an administrator");
    Expect(status("POST", path, "naim_sa_reader") == 403,
           std::string(path) + " needs the hostd:write scope");
    Expect(status("POST", path, "admin-web") == 404,
           std::string(path) + " is open to an administrator");
    Expect(status("POST", path, "naim_sa_deployer") == 404,
           std::string(path) + " is open to a deployer account");
  }
  Expect(status("GET", "/api/v1/hostd/hosts", "naim_sa_reader") == 404,
         "controller:read can list nodes");
  Expect(status("GET", "/api/v1/hostd/hosts", "naim_key_reader_owned") == 404,
         "a key of an ordinary user can read");
  Expect(status("POST", "/api/v1/hostd/hosts/n1/rotate-key",
                "naim_key_reader_owned") == 403,
         "a key cannot exceed the role of its owner");

  const auto knowledge_refusal = [&](const std::string &path) {
    HttpRequest request;
    request.method = "POST";
    request.path = path;
    request.headers["cookie"] = "naim.sid=reader-web";
    return router.HandleRequest(request).body.find("knowledge vault changes") !=
           std::string::npos;
  };
  Expect(knowledge_refusal("/api/v1/knowledge-vault/apply"),
         "a reader cannot start the knowledge vault");
  // Without the vault handler a search ends in the general gate, so the test
  // checks only that the knowledge vault check lets the search pass.
  Expect(!knowledge_refusal("/api/v1/knowledge-vault/search"),
         "a reader can search the knowledge vault");
  // Private owner data is not open through the raw routes, except for an
  // administrator.
  const auto protected_refusal = [&](const std::string &method, const std::string &path,
                                     const json &body, const std::string &credential) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    if (!body.is_null()) request.body = body.dump();
    if (credential.starts_with("naim_sa_")) {
      request.headers["authorization"] = "Bearer " + credential;
    } else {
      request.headers["cookie"] = "naim.sid=" + credential;
    }
    return router.HandleRequest(request).body.find("protected_knowledge") != std::string::npos;
  };
  for (const auto *credential : {"reader-web"}) {
    Expect(protected_refusal("GET", "/api/v1/knowledge-vault/blocks/skill-data-0-1-2-3", nullptr,
                             credential) &&
               protected_refusal("GET", "/api/v1/knowledge-vault/blocks/subject-memory-1", nullptr,
                                 credential) &&
               protected_refusal("POST", "/api/v1/knowledge-vault/search",
                                 json{{"query", "x"},
                                      {"scope_ids", json::array({"external_subject:a:b"})}},
                                 credential),
           std::string(credential) + " cannot read private owner data");
    Expect(!protected_refusal("POST", "/api/v1/knowledge-vault/search",
                              json{{"query", "x"}, {"owner_scope", "owner:abc"}}, credential) &&
               !protected_refusal("GET", "/api/v1/knowledge-vault/blocks/public-1", nullptr,
                                  credential),
           std::string(credential) + " keeps ordinary knowledge reads");
  }
  Expect(!protected_refusal("GET", "/api/v1/knowledge-vault/blocks/skill-data-0-1-2-3", nullptr,
                            "admin-web"),
         "an administrator keeps the raw routes");

  HttpRequest stream;
  stream.path = "/api/v1/live/stream";
  Expect(router.AuthorizeOperatorStream(stream).has_value(),
         "an event stream needs a login");
  stream.headers["cookie"] = "naim.sid=reader-web";
  Expect(!router.AuthorizeOperatorStream(stream).has_value(),
         "a signed-in user can open an event stream");

  AuthHttpService auth_http{AuthHttpSupport(auth, naim::test::kDefaultSettings)};
  HttpRequest logout;
  logout.method = "POST";
  logout.path = "/api/v1/auth/logout";
  logout.headers["cookie"] = "naim.sid=reader-web";
  Expect(auth_http.HandleRequest(db_path.string(), naim::controller::RoutedRequest(logout))->status_code == 200,
         "logout succeeds");
  Expect(router.AuthorizeOperatorStream(stream).has_value(),
         "logout revokes the session");
  std::cout << "ok: operator-routes-require-access" << '\n';
}

// The key of an MCP client is a service account row. Only its owner gets a new
// secret, on the key routes. An administrator can still revoke it.
void TestServiceAccountRoutesKeepMcpKeys() {
  auto temp = MakeTempDir("naim-service-account-mcp-key");
  const auto db_path = (temp.path / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("admin");
  store.CreateRegistrationInvite(admin.id, "invite-user", "2099-01-01 00:00:00");
  const auto user = store.CreateInvitedUser("invite-user", "user");
  AuthSupportService auth;
  AuthHttpService service{AuthHttpSupport(auth, naim::test::kDefaultSettings)};
  const auto admin_session = auth.CreateControllerSession(store, admin.id, "web");
  naim::controller::McpKeys keys(db_path);
  const auto issued = keys.Issue(
      user.id, {{"name", "Reader"}, {"model", "Any"}, {"permissions", {{"planes", {{"read", true}}}}}});
  const auto id = issued.at("key").at("id").get<std::string>();
  const auto secret = issued.at("secret").get<std::string>();
  const auto call = [&](const std::string& method, const std::string& suffix, const json& body) {
    HttpRequest request;
    request.method = method;
    request.path = "/api/v1/auth/service-accounts" + suffix;
    request.headers["x-naim-session-token"] = admin_session;
    request.body = body.dump();
    return *service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
  };
  const auto name = store.LoadServiceAccountById(id)->name;
  const auto refused = [&](const HttpResponse& response, int status, const std::string& code) {
    Expect(response.status_code == status && response.body.find(code) != std::string::npos,
           "expected " + code + ": " + response.body);
    Expect(!keys.Authenticate(secret).is_null(), "the key of the user must stay valid");
  };
  refused(call("POST", "/" + id + "/rotate", json::object()), 403, "mcp_key_owner_required");
  for (const bool ensure : {true, false}) {
    for (const auto& taken : {name, std::string("key-other")}) {
      refused(call("POST", "",
                   {{"name", taken}, {"scopes", json::array({"controller:read"})},
                    {"ensure", ensure}}),
              400, "reserved_service_account_name");
    }
  }
  Expect(call("DELETE", "/" + id, json::object()).status_code == 200,
         "an administrator revokes the MCP key of a user");
  bool accepted = true;
  try {
    accepted = !keys.Authenticate(secret).is_null();
  } catch (const std::exception&) {
    accepted = false;
  }
  Expect(!accepted, "a revoked MCP key must stop");
}

void TestSkillAuthoringJobRoutes() {
  auto temp = MakeTempDir("naim-skill-authoring-job-routes");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("admin");
  store.CreateRegistrationInvite(admin.id, "invite-reader", "2099-01-01 00:00:00");
  const auto reader = store.CreateInvitedUser("invite-reader", "reader");
  store.CreateRegistrationInvite(admin.id, "invite-other", "2099-01-01 00:00:00");
  const auto other = store.CreateInvitedUser("invite-other", "other");
  for (const auto &[token, user_id] :
       std::vector<std::pair<std::string, int>>{
           {"admin-web", admin.id}, {"reader-web", reader.id}, {"other-web", other.id}}) {
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex(token);
    session.user_id = user_id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
  }
  const std::string plane = "jobs-plane";
  store.ReplaceDesiredState(BuildProtectedDesiredState(plane), 1);
  const auto add_job = [&](const std::string &id, const std::string &owner_kind,
                           std::optional<int> owner_user_id, const std::string &session) {
    naim::SkillAuthoringJobRecord job;
    job.id = id;
    job.plane_name = plane;
    job.owner_kind = owner_kind;
    job.owner_user_id = owner_user_id;
    job.session_id = session;
    job.task = "task of " + id;
    Expect(store.InsertSkillAuthoringJob(job, 2, 20).empty(), "the job is stored");
  };
  add_job("reader-job", "user", reader.id, "s1");
  add_job("other-job", "user", other.id, "s2");
  add_job("anonymous-job", "anonymous", std::nullopt, "s3");

  AuthSupportService auth;
  naim::controller::ControllerRuntimeSupportService runtime;
  naim::controller::DesiredStatePolicyService policy;
  naim::controller::InteractionRuntimeSupportService interaction_runtime;
  InteractionHttpService interaction{InteractionHttpSupport(runtime, policy, interaction_runtime,
                                                            naim::test::kDefaultSettings.control)};
  naim::controller::ControllerHealthService health;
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
  naim::controller::ControllerHttpRouter router(db_path.string(), temp.path.string(), false, auth,
                                                interaction, health, {}, {},
                                                naim::test::kDefaultSettings, std::move(deps));
  const std::string base = "/api/v1/planes/" + plane + "/skill-authoring/jobs";
  const auto call = [&](const std::string &method, const std::string &path,
                        const std::string &credential) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    if (!credential.empty()) request.headers["cookie"] = "naim.sid=" + credential;
    const auto response = router.HandleRequest(request);
    return std::make_pair(response.status_code, json::parse(response.body, nullptr, false));
  };
  const auto ids = [](const json &payload) {
    std::vector<std::string> result;
    for (const auto &job : payload.at("jobs")) result.push_back(job.at("jobId"));
    std::sort(result.begin(), result.end());
    return result;
  };
  Expect(call("GET", base, "").first == 401, "the job API needs a plane credential");
  auto listed = call("GET", base, "reader-web");
  Expect(listed.first == 200 && ids(listed.second) == std::vector<std::string>{"reader-job"},
         "an owner lists only its jobs");
  listed = call("GET", base, "admin-web");
  Expect(listed.first == 200 &&
             ids(listed.second) ==
                 std::vector<std::string>{"anonymous-job", "other-job", "reader-job"},
         "an administrator lists all jobs of the plane");
  {
    HttpRequest request;
    request.method = "GET";
    request.path = base;
    request.query_params["limit"] = "0";
    request.headers["cookie"] = "naim.sid=admin-web";
    Expect(router.HandleRequest(request).status_code == 400, "the limit is checked");
  }
  {
    add_job("admin-job", "user", admin.id, "s4");
    HttpRequest request;
    request.method = "GET";
    request.path = base;
    request.mcp_identity = McpRequestIdentity{admin.id, "key", true};
    const auto response = router.HandleRequest(request);
    Expect(response.status_code == 200 &&
               ids(json::parse(response.body)) == std::vector<std::string>{"admin-job"},
           "the MCP key of an administrator sees only the jobs of its owner");
  }
  {
    // The chat of a user: the MCP key of another owner does not find it.
    for (const auto &[id, owner] : std::vector<std::pair<std::string, int>>{
             {"reader-chat", reader.id}, {"admin-chat", admin.id}}) {
      naim::InteractionSessionRecord record;
      record.session_id = id;
      record.plane_name = plane;
      record.owner_kind = "user";
      record.owner_user_id = owner;
      record.auth_session_kind = "web";
      store.UpsertInteractionSession(record);
    }
    const auto chat = [&](const std::string &method, const std::string &suffix, int owner) {
      HttpRequest request;
      request.method = method;
      request.path = "/api/v1/planes/" + plane + "/interaction/sessions" + suffix;
      request.mcp_identity = McpRequestIdentity{owner, "key", false};
      return router.HandleRequest(request);
    };
    const auto own = chat("GET", "", reader.id);
    Expect(own.status_code == 200 && own.body.contains("reader-chat") &&
               !own.body.contains("admin-chat"),
           "an MCP key lists only the chats of its owner: " + own.body);
    const auto admin_list = chat("GET", "", admin.id);
    Expect(admin_list.status_code == 200 && admin_list.body.contains("admin-chat") &&
               !admin_list.body.contains("reader-chat"),
           "the MCP key of an administrator lists only the chats of its owner");
    Expect(chat("GET", "/admin-chat", reader.id).status_code == 404 &&
               chat("GET", "/reader-chat", admin.id).status_code == 404 &&
               chat("DELETE", "/reader-chat", admin.id).status_code == 404,
           "an MCP key must not read or delete the chat of another user");
    Expect(chat("GET", "/reader-chat", reader.id).status_code == 200 &&
               chat("DELETE", "/reader-chat", reader.id).status_code == 200 &&
               chat("GET", "/reader-chat", reader.id).status_code == 404,
           "an MCP key reads and deletes the chat of its owner");
  }
  auto read = call("GET", base + "/reader-job", "reader-web");
  Expect(read.first == 200 && read.second.at("status") == "queued" &&
             read.second.at("task") == "task of reader-job",
         "an owner reads its job");
  Expect(call("GET", base + "/other-job", "reader-web").first == 404 &&
             call("GET", base + "/anonymous-job", "reader-web").first == 404,
         "an owner cannot read the job of another owner");
  Expect(call("GET", base + "/other-job", "admin-web").first == 200,
         "an administrator reads every job of the plane");
  Expect(call("GET", "/api/v1/planes/missing-plane/skill-authoring/jobs/reader-job", "admin-web")
                 .first == 404,
         "a job is read only through its plane");
  Expect(call("GET", base + "/reader-job/cancel", "reader-web").first == 405 &&
             call("POST", base + "/reader-job", "reader-web").first == 405,
         "the job routes check the method");
  Expect(call("POST", base + "/other-job/cancel", "reader-web").first == 404,
         "an owner cannot cancel the job of another owner");
  const auto cancelled = call("POST", base + "/reader-job/cancel", "reader-web");
  Expect(cancelled.first == 200 && cancelled.second.at("status") == "cancelled",
         "an owner cancels its open job");
  Expect(call("POST", base + "/reader-job/cancel", "reader-web").first == 409,
         "a finished job cannot be cancelled");
  Expect(call("POST", base + "/other-job/cancel", "admin-web").first == 200,
         "an administrator cancels a job of the plane");
}


} // namespace


// The routes of client executors: plane credential, method and route checks
// before any plane resolution.
void TestSkillCallRoutes() {
  auto temp = MakeTempDir("naim-skill-call-routes");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("admin");
  naim::AuthSessionRecord session;
  session.token_hash = naim::ComputeSha256Hex("calls-web");
  session.user_id = admin.id;
  session.session_kind = "web";
  session.expires_at = "2099-01-01 00:00:00";
  store.InsertAuthSession(session);
  const std::string plane = "calls-plane";
  store.ReplaceDesiredState(BuildProtectedDesiredState(plane), 1);
  AuthSupportService auth;
  naim::controller::ControllerRuntimeSupportService runtime;
  naim::controller::DesiredStatePolicyService policy;
  naim::controller::InteractionRuntimeSupportService interaction_runtime;
  InteractionHttpService interaction{InteractionHttpSupport(runtime, policy, interaction_runtime,
                                                            naim::test::kDefaultSettings.control)};
  naim::controller::ControllerHealthService health;
  naim::controller::ControllerHttpRouter::Deps deps;
  deps.build_json_response = [](int status, const json &payload,
                                const std::map<std::string, std::string> &headers) {
    HttpResponse response;
    response.status_code = status;
    response.body = payload.dump();
    response.headers = headers;
    return response;
  };
  naim::controller::ControllerHttpRouter router(db_path.string(), temp.path.string(), false, auth,
                                                interaction, health, {}, {},
                                                naim::test::kDefaultSettings, std::move(deps));
  const auto call = [&](const std::string &method, const std::string &path, bool signed_in) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    request.body = "{}";
    if (signed_in) request.headers["cookie"] = "naim.sid=calls-web";
    const auto response = router.HandleRequest(request);
    return std::make_pair(response.status_code, json::parse(response.body, nullptr, false));
  };
  const std::string base = "/api/v1/planes/" + plane + "/interaction/";
  const std::string id(32, 'a');
  for (const auto &route : std::vector<std::string>{"skill-runs", "skill-calls/" + id + "/ctx"}) {
    Expect(call("POST", base + route, false).first == 401,
           "a skill call route needs the plane credential");
  }
  Expect(call("GET", base + "skill-calls/" + id + "/packages/" + std::string(64, 'b'), false)
                 .first == 401,
         "the package route needs the plane credential");
  Expect(call("GET", base + "skill-runs", true).first == 405,
         "skill-runs accepts POST only");
  Expect(call("POST", base + "skill-calls/" + id + "/packages/x", true).first == 405,
         "the package route accepts GET only");
  Expect(call("POST", base + "skill-calls/" + id + "/other", true).first == 404,
         "an unknown skill call route is not found");
  Expect(call("POST", "/api/v1/planes/missing-plane/interaction/skill-runs", true).first == 404,
         "an unknown plane is not found");
  std::cout << "ok: skill-call-routes" << '\n';
}

int auth_http_service_tests() {
  TestBootstrapRequiresDirectLoopback();
  TestSshVerifyCanIssueCookieOnlySession();
  TestUserStorageAdminApiAndSecuredChallengeGuards();
  TestPlaneServiceSessionIsScopedAndAccepted();
  TestServiceAccountsAreHashedScopedAndRotatable();
  TestServiceAccountStatusIsOwnActiveMetadataOnly();
  TestSubjectSyncIdentityAdmission();
  TestInstallationGrantExchangeIsBoundEncryptedAndAudited();
  TestPendingAuthFlowCapacityIsBounded();
  TestPersonalEmailSessionAndOriginGuards();
  TestOperatorRoutesRequireAccess();
  TestServiceAccountRoutesKeepMcpKeys();
  TestSkillAuthoringJobRoutes();
  TestSkillCallRoutes();
  std::cout << "auth_http_service_tests passed" << '\n';
  return 0;
}
