#include "naim/api/maglev/maglev_device_http_service.h"

#include <cctype>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/sqlite_store_support.h"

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

HttpRequest AuthenticatedRequest(const std::string &token) {
  HttpRequest request;
  request.headers["x-naim-session-token"] = token;
  return request;
}

HttpRequest AuthenticatedPlaneRequest(const std::string &token,
                                      const std::string &plane_name) {
  auto request = AuthenticatedRequest(token);
  request.headers["x-naim-plane-name"] = plane_name;
  return request;
}

} // namespace

int maglev_device_http_service_tests() {

  const auto temp = MakeTempDir("naim-maglev-device-http");
  const auto db_path = temp.path / "controller.sqlite";
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto user = store.CreateBootstrapAdmin("admin");
  const std::string token = "test-session-token";
  store.InsertAuthSession(naim::AuthSessionRecord{
      naim::ComputeSha256Hex(token),
      user.id,
      "web",
      "",
      "2999-01-01 00:00:00",
      "",
      "",
      "",
      "",
      0,
  });
  const std::string plane_token = "test-plane-session-token";
  store.InsertAuthSession(naim::AuthSessionRecord{
      naim::ComputeSha256Hex(plane_token),
      user.id,
      "ssh",
      "maglev-service",
      "2999-01-01 00:00:00",
      "",
      "",
      "",
      "",
      0,
  });
  const std::string secured_token = "test-secured-session-token";
  store.UpsertSecuredConnectionUser(naim::SecuredConnectionUserRecord{
      "secured-user-1",
      "secured-maglev-user",
      "-----BEGIN PUBLIC KEY-----\nRSA-SECURED\n-----END PUBLIC KEY-----",
      "secured-fingerprint",
      "secured maglev user",
      "2999-01-01 00:00:00",
      "",
      "",
      "",
  });
  store.InsertSecuredConnectionSession(naim::SecuredConnectionSessionRecord{
      naim::ComputeSha256Hex(secured_token),
      "secured-user-1",
      "maglev-service",
      "2999-01-01 00:00:00",
      "",
      "",
      "",
  });

  AuthSupportService auth_support;
  naim::controller::MaglevDeviceHttpService service(auth_support);

  HttpRequest unauthorized;
  unauthorized.method = "GET";
  unauthorized.path = "/api/v1/maglev/devices";
  const auto unauthorized_response =
      service.HandleRequest(db_path.string(), unauthorized);
  Expect(unauthorized_response.has_value(),
         "unauthorized request should be handled");
  Expect(unauthorized_response->status_code == 401,
         "device registry should require auth");

  auto register_request = AuthenticatedRequest(token);
  register_request.method = "POST";
  register_request.path = "/api/v1/maglev/devices/register";
  register_request.body =
      json{
          {"deviceId", "maglev-device-test"},
          {"deviceName", "desktop-main"},
          {"role", "owner"},
          {"publicKey",
           "-----BEGIN PUBLIC KEY-----\nRSA-TEST\n-----END PUBLIC KEY-----"},
          {"signatureAlgorithm", "rsa-pss-sha256-envelope-v1"},
          {"deviceAddress", "mgv1-1111111111111111111111111111111111111111"},
          {"scopes", json::array({"chat", "kv_context"})},
          {"relayUrl", "https://controller.example.test/api/v1/maglev/relay"},
          {"lanEndpoint", "192.168.1.10:4747"},
      }
          .dump();
  const auto register_response =
      service.HandleRequest(db_path.string(), register_request);
  Expect(register_response.has_value(), "register request should be handled");
  Expect(register_response->status_code == 200,
         "register request should succeed");

  auto surface_register_request = AuthenticatedRequest(token);
  surface_register_request.method = "POST";
  surface_register_request.path = "/api/v1/maglev/devices/register";
  surface_register_request.body =
      json{
          {"deviceId", "maglev-device-phone"},
          {"deviceName", "phone-surface"},
          {"role", "surface"},
          {"publicKey",
           "-----BEGIN PUBLIC KEY-----\nRSA-PHONE\n-----END PUBLIC KEY-----"},
          {"signatureAlgorithm", "rsa-pss-sha256-envelope-v1"},
          {"deviceAddress", "mgv1-2222222222222222222222222222222222222222"},
          {"scopes", json::array({"chat", "notifications"})},
          {"relayUrl", "https://controller.example.test/api/v1/maglev/relay"},
      }
          .dump();
  const auto surface_register_response =
      service.HandleRequest(db_path.string(), surface_register_request);
  Expect(surface_register_response.has_value(),
         "surface register request should be handled");
  Expect(surface_register_response->status_code == 200,
         "surface register request should succeed");

  auto active_request = AuthenticatedRequest(token);
  active_request.method = "POST";
  active_request.path = "/api/v1/maglev/devices/active";
  active_request.body = json{{"deviceId", "maglev-device-test"},
                             {"leaseExpiresAt", "2999-01-01 00:05:00"}}
                            .dump();
  const auto active_response =
      service.HandleRequest(db_path.string(), active_request);
  Expect(active_response.has_value(), "active request should be handled");
  Expect(active_response->status_code == 200, "active request should succeed");

  auto list_request = AuthenticatedRequest(token);
  list_request.method = "GET";
  list_request.path = "/api/v1/maglev/devices";
  const auto list_response =
      service.HandleRequest(db_path.string(), list_request);
  Expect(list_response.has_value(), "list request should be handled");
  Expect(list_response->status_code == 200, "list request should succeed");
  const auto list_payload = json::parse(list_response->body);
  Expect(list_payload.at("devices").size() == 2,
         "registered devices should be listed");
  Expect(list_payload.at("activeSurface").at("deviceId") ==
             "maglev-device-test",
         "active surface should be persisted");
  Expect(list_payload.at("devices").at(0).at("publicKeyPresent").get<bool>(),
         "device list should expose key presence");
  Expect(!list_payload.at("devices")
              .at(0)
              .value("publicKey", std::string{})
              .empty(),
         "device list should expose same-principal public key for mesh "
         "signature verification");
  Expect(list_payload.at("devices").at(0).value("signatureAlgorithm",
                                                std::string{}) ==
             "rsa-pss-sha256-envelope-v1",
         "device list should expose RSA signature algorithm");
  Expect(!list_payload.at("devices")
              .at(0)
              .value("deviceAddress", std::string{})
              .empty(),
         "device list should expose stable Maglev device address");

  auto plane_register_request =
      AuthenticatedPlaneRequest(plane_token, "maglev-service");
  plane_register_request.method = "POST";
  plane_register_request.path = "/api/v1/maglev/devices/register";
  plane_register_request.body =
      json{
          {"deviceId", "maglev-device-plane-auth"},
          {"deviceName", "laptop-surface"},
          {"role", "surface"},
          {"publicKey",
           "-----BEGIN PUBLIC KEY-----\nRSA-LAPTOP\n-----END PUBLIC KEY-----"},
          {"signatureAlgorithm", "rsa-pss-sha256-envelope-v1"},
          {"deviceAddress", "mgv1-3333333333333333333333333333333333333333"},
          {"scopes", json::array({"chat"})},
      }
          .dump();
  const auto plane_register_response =
      service.HandleRequest(db_path.string(), plane_register_request);
  Expect(plane_register_response.has_value(),
         "plane-scoped register request should be handled");
  Expect(plane_register_response->status_code == 200,
         "plane-scoped SSH session should authorize mesh endpoints");

  auto plane_cleanup_request =
      AuthenticatedPlaneRequest(plane_token, "maglev-service");
  plane_cleanup_request.method = "POST";
  plane_cleanup_request.path = "/api/v1/maglev/devices/revoke";
  plane_cleanup_request.body =
      json{{"deviceId", "maglev-device-plane-auth"}}.dump();
  const auto plane_cleanup_response =
      service.HandleRequest(db_path.string(), plane_cleanup_request);
  Expect(plane_cleanup_response.has_value(),
         "plane-scoped cleanup request should be handled");
  Expect(plane_cleanup_response->status_code == 200,
         "plane-scoped SSH session should authorize mesh revocation");

  auto secured_register_request =
      AuthenticatedPlaneRequest(secured_token, "maglev-service");
  secured_register_request.method = "POST";
  secured_register_request.path = "/api/v1/maglev/devices/register";
  secured_register_request.body =
      json{
          {"deviceId", "maglev-device-secured-auth"},
          {"deviceName", "secured-phone"},
          {"role", "surface"},
          {"publicKey",
           "-----BEGIN PUBLIC KEY-----\nRSA-SECURED-DEVICE\n-----END PUBLIC "
           "KEY-----"},
          {"signatureAlgorithm", "rsa-pss-sha256-envelope-v1"},
          {"deviceAddress", "mgv1-4444444444444444444444444444444444444444"},
          {"scopes", json::array({"chat"})},
      }
          .dump();
  const auto secured_register_response =
      service.HandleRequest(db_path.string(), secured_register_request);
  Expect(secured_register_response.has_value(),
         "secured connection register request should be handled");
  Expect(secured_register_response->status_code == 200,
         "secured connection session should authorize mesh registration");

  auto relay_send_request = AuthenticatedRequest(token);
  relay_send_request.method = "POST";
  relay_send_request.path = "/api/v1/maglev/relay/send";
  relay_send_request.body =
      json{
          {"messageId", "mesh-message-1"},
          {"sourceDeviceId", "maglev-device-phone"},
          {"targetDeviceId", "maglev-device-test"},
          {"payloadCiphertext",
           json{{"capability", "chat"}, {"prompt", "status please"}}.dump()},
          {"expiresAt", "2999-01-01 00:05:00"},
      }
          .dump();
  const auto relay_send_response =
      service.HandleRequest(db_path.string(), relay_send_request);
  Expect(relay_send_response.has_value(), "relay send should be handled");
  Expect(relay_send_response->status_code == 200, "relay send should succeed");

  auto relay_poll_request = AuthenticatedRequest(token);
  relay_poll_request.method = "POST";
  relay_poll_request.path = "/api/v1/maglev/relay/poll";
  relay_poll_request.body =
      json{{"deviceId", "maglev-device-test"}, {"limit", 10}}.dump();
  const auto relay_poll_response =
      service.HandleRequest(db_path.string(), relay_poll_request);
  Expect(relay_poll_response.has_value(), "relay poll should be handled");
  Expect(relay_poll_response->status_code == 200, "relay poll should succeed");
  const auto relay_poll_payload = json::parse(relay_poll_response->body);
  Expect(relay_poll_payload.at("messages").size() == 1,
         "relay poll should return queued message");
  Expect(relay_poll_payload.at("messages").at(0).at("sourceDeviceId") ==
             "maglev-device-phone",
         "relay message source should be preserved");

  auto relay_ack_request = AuthenticatedRequest(token);
  relay_ack_request.method = "POST";
  relay_ack_request.path = "/api/v1/maglev/relay/ack";
  relay_ack_request.body = json{{"deviceId", "maglev-device-test"},
                                {"messageIds", json::array({"mesh-message-1"})}}
                               .dump();
  const auto relay_ack_response =
      service.HandleRequest(db_path.string(), relay_ack_request);
  Expect(relay_ack_response.has_value(), "relay ack should be handled");
  Expect(relay_ack_response->status_code == 200, "relay ack should succeed");

  const auto relay_poll_after_ack =
      service.HandleRequest(db_path.string(), relay_poll_request);
  Expect(relay_poll_after_ack.has_value(),
         "relay poll after ack should be handled");
  const auto relay_poll_after_ack_payload =
      json::parse(relay_poll_after_ack->body);
  Expect(relay_poll_after_ack_payload.at("messages").empty(),
         "acked relay message should not be returned again");

  auto revoke_request = AuthenticatedRequest(token);
  revoke_request.method = "POST";
  revoke_request.path = "/api/v1/maglev/devices/revoke";
  revoke_request.body = json{{"deviceId", "maglev-device-test"}}.dump();
  const auto revoke_response =
      service.HandleRequest(db_path.string(), revoke_request);
  Expect(revoke_response.has_value(), "revoke request should be handled");
  Expect(revoke_response->status_code == 200, "revoke request should succeed");

  const auto list_after_revoke =
      service.HandleRequest(db_path.string(), list_request);
  Expect(list_after_revoke.has_value(), "post-revoke list should be handled");
  const auto revoked_payload = json::parse(list_after_revoke->body);
  Expect(revoked_payload.at("devices").size() == 1,
         "non-revoked surface device should remain listed");
  Expect(revoked_payload.at("devices").at(0).at("deviceId") ==
             "maglev-device-phone",
         "revoked owner device should not be listed");

  std::cout << "ok: maglev-device-http-service\n";
  return 0;
}
