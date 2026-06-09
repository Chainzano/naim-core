#include "maglev/maglev_device_http_service.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {

using nlohmann::json;
using Statement = naim::SqliteStatement;

struct ScopedSqliteDb {
  sqlite3* db = nullptr;

  explicit ScopedSqliteDb(const std::string& db_path) {
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
      std::string message = db == nullptr ? "unknown sqlite error" : sqlite3_errmsg(db);
      if (db != nullptr) {
        sqlite3_close(db);
        db = nullptr;
      }
      throw std::runtime_error("failed to open controller database: " + message);
    }
    char* error = nullptr;
    if (sqlite3_exec(db, "PRAGMA foreign_keys=ON;", nullptr, nullptr, &error) != SQLITE_OK) {
      std::string message = error == nullptr ? "unknown sqlite error" : error;
      sqlite3_free(error);
      throw std::runtime_error("failed to enable sqlite foreign keys: " + message);
    }
  }

  ~ScopedSqliteDb() {
    if (db != nullptr) {
      sqlite3_close(db);
    }
  }

  ScopedSqliteDb(const ScopedSqliteDb&) = delete;
  ScopedSqliteDb& operator=(const ScopedSqliteDb&) = delete;
};

HttpResponse BuildJsonResponse(int status_code, const json& payload) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump(2);
  return response;
}

bool ShouldHandlePath(const std::string& path) {
  return path == "/api/v1/maglev/devices" ||
         path == "/api/v1/maglev/devices/register" ||
         path == "/api/v1/maglev/devices/presence" ||
         path == "/api/v1/maglev/devices/active" ||
         path == "/api/v1/maglev/devices/revoke" ||
         path == "/api/v1/maglev/relay/send" ||
         path == "/api/v1/maglev/relay/poll" ||
         path == "/api/v1/maglev/relay/ack";
}

std::string TrimCopy(const std::string& value) {
  const auto begin = value.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return "";
  }
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(begin, end - begin + 1);
}

std::string LowercaseCopy(std::string value) {
  std::transform(
      value.begin(),
      value.end(),
      value.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

std::optional<std::string> FindHeaderString(
    const HttpRequest& request,
    const std::string& name) {
  const std::string lowered_name = LowercaseCopy(name);
  for (const auto& [key, value] : request.headers) {
    if (LowercaseCopy(key) == lowered_name) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<std::string> PlaneNameFromRequest(const HttpRequest& request) {
  if (const auto header = FindHeaderString(request, "x-naim-plane-name");
      header.has_value()) {
    const auto plane_name = TrimCopy(*header);
    if (!plane_name.empty()) {
      return plane_name;
    }
  }
  return std::nullopt;
}

json ParseJsonBody(const HttpRequest& request) {
  const auto parsed = json::parse(request.body, nullptr, false);
  if (!parsed.is_object()) {
    throw std::invalid_argument("request body must be a JSON object");
  }
  return parsed;
}

std::string RequiredString(const json& payload, const std::string& key) {
  const auto value = payload.value(key, std::string{});
  if (value.empty()) {
    throw std::invalid_argument(key + " is required");
  }
  return value;
}

json ReadDeviceRow(sqlite3_stmt* row) {
  auto text = [&](int index) {
    const unsigned char* value = sqlite3_column_text(row, index);
    return value == nullptr ? std::string{} : reinterpret_cast<const char*>(value);
  };
  const auto scopes = json::parse(text(5), nullptr, false);
  return json{
      {"deviceId", text(0)},
      {"userId", sqlite3_column_int(row, 1)},
      {"deviceName", text(2)},
      {"role", text(3)},
      {"publicKeyPresent", !text(4).empty()},
      {"scopes", scopes.is_array() ? scopes : json::array()},
      {"relayUrl", text(6)},
      {"lanEndpoint", text(7)},
      {"transportMode", text(8)},
      {"lastSeenAt", text(9)},
      {"active", sqlite3_column_int(row, 10) != 0},
      {"createdAt", text(11)},
      {"updatedAt", text(12)},
      {"revokedAt", text(13)},
  };
}

json LoadDevices(sqlite3* db, int user_id) {
  Statement statement(
      db,
      "SELECT device_id,user_id,device_name,device_role,public_key,scopes_json,"
      "relay_url,lan_endpoint,transport_mode,last_seen_at,active,created_at,updated_at,revoked_at "
      "FROM maglev_devices WHERE user_id = ?1 AND revoked_at = '' "
      "ORDER BY active DESC, last_seen_at DESC, device_name ASC;");
  statement.BindInt(1, user_id);
  json devices = json::array();
  while (statement.StepRow()) {
    devices.push_back(ReadDeviceRow(statement.raw()));
  }
  return devices;
}

json LoadActiveSurface(sqlite3* db, int user_id) {
  Statement statement(
      db,
      "SELECT active.device_id, active.lease_expires_at, active.updated_at, devices.device_name "
      "FROM maglev_active_surfaces active "
      "JOIN maglev_devices devices ON devices.device_id = active.device_id "
      "WHERE active.user_id = ?1 AND devices.revoked_at = '';");
  statement.BindInt(1, user_id);
  if (!statement.StepRow()) {
    return nullptr;
  }
  auto text = [&](int index) {
    const unsigned char* value = sqlite3_column_text(statement.raw(), index);
    return value == nullptr ? std::string{} : reinterpret_cast<const char*>(value);
  };
  return json{
      {"deviceId", text(0)},
      {"leaseExpiresAt", text(1)},
      {"updatedAt", text(2)},
      {"deviceName", text(3)},
  };
}

void EnsureDeviceBelongsToUser(sqlite3* db, int user_id, const std::string& device_id) {
  Statement statement(
      db,
      "SELECT 1 FROM maglev_devices WHERE user_id = ?1 AND device_id = ?2 AND revoked_at = '';");
  statement.BindInt(1, user_id);
  statement.BindText(2, device_id);
  if (!statement.StepRow()) {
    throw std::runtime_error("device is not registered for the authenticated user");
  }
}

void EnsureDeviceIdIsAvailable(sqlite3* db, int user_id, const std::string& device_id) {
  Statement statement(db, "SELECT user_id FROM maglev_devices WHERE device_id = ?1;");
  statement.BindText(1, device_id);
  if (!statement.StepRow()) {
    return;
  }
  const int owner_user_id = sqlite3_column_int(statement.raw(), 0);
  if (owner_user_id != user_id) {
    throw std::invalid_argument("deviceId is already registered for another user");
  }
}

json RegisterDevice(sqlite3* db, int user_id, const json& payload) {
  const auto device_id = RequiredString(payload, "deviceId");
  const auto device_name = RequiredString(payload, "deviceName");
  EnsureDeviceIdIsAvailable(db, user_id, device_id);
  const auto role = payload.value("role", std::string("owner"));
  const auto public_key = payload.value("publicKey", std::string{});
  const auto scopes = payload.contains("scopes") && payload.at("scopes").is_array()
                          ? payload.at("scopes")
                          : json::array();
  const auto relay_url = payload.value("relayUrl", std::string{});
  const auto lan_endpoint = payload.value("lanEndpoint", std::string{});
  Statement statement(
      db,
      "INSERT INTO maglev_devices("
      "device_id,user_id,device_name,device_role,public_key,scopes_json,relay_url,lan_endpoint,"
      "transport_mode,last_seen_at,updated_at"
      ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,'registered',CURRENT_TIMESTAMP,CURRENT_TIMESTAMP) "
      "ON CONFLICT(device_id) DO UPDATE SET "
      "device_name=excluded.device_name,"
      "device_role=excluded.device_role,"
      "public_key=excluded.public_key,"
      "scopes_json=excluded.scopes_json,"
      "relay_url=excluded.relay_url,"
      "lan_endpoint=excluded.lan_endpoint,"
      "transport_mode='registered',"
      "last_seen_at=CURRENT_TIMESTAMP,"
      "updated_at=CURRENT_TIMESTAMP,"
      "revoked_at='';");
  statement.BindText(1, device_id);
  statement.BindInt(2, user_id);
  statement.BindText(3, device_name);
  statement.BindText(4, role.empty() ? std::string("owner") : role);
  statement.BindText(5, public_key);
  statement.BindText(6, scopes.dump());
  statement.BindText(7, relay_url);
  statement.BindText(8, lan_endpoint);
  statement.StepDone();
  return json{{"status", "registered"}, {"deviceId", device_id}};
}

json UpdatePresence(sqlite3* db, int user_id, const json& payload) {
  const auto device_id = RequiredString(payload, "deviceId");
  EnsureDeviceBelongsToUser(db, user_id, device_id);
  Statement statement(
      db,
      "UPDATE maglev_devices SET "
      "relay_url = ?3,"
      "lan_endpoint = ?4,"
      "transport_mode = ?5,"
      "last_seen_at = CURRENT_TIMESTAMP,"
      "updated_at = CURRENT_TIMESTAMP "
      "WHERE user_id = ?1 AND device_id = ?2 AND revoked_at = '';");
  statement.BindInt(1, user_id);
  statement.BindText(2, device_id);
  statement.BindText(3, payload.value("relayUrl", std::string{}));
  statement.BindText(4, payload.value("lanEndpoint", std::string{}));
  statement.BindText(5, payload.value("transportMode", std::string("unknown")));
  statement.StepDone();
  return json{{"status", "presence_updated"}, {"deviceId", device_id}};
}

json UpdateActiveSurface(sqlite3* db, int user_id, const json& payload) {
  const auto device_id = RequiredString(payload, "deviceId");
  EnsureDeviceBelongsToUser(db, user_id, device_id);
  const auto lease_expires_at = payload.value("leaseExpiresAt", std::string{});
  Statement clear_statement(
      db,
      "UPDATE maglev_devices SET active = 0, updated_at = CURRENT_TIMESTAMP WHERE user_id = ?1;");
  clear_statement.BindInt(1, user_id);
  clear_statement.StepDone();
  Statement active_statement(
      db,
      "UPDATE maglev_devices SET active = 1, last_seen_at = CURRENT_TIMESTAMP, "
      "updated_at = CURRENT_TIMESTAMP WHERE user_id = ?1 AND device_id = ?2;");
  active_statement.BindInt(1, user_id);
  active_statement.BindText(2, device_id);
  active_statement.StepDone();
  Statement lease_statement(
      db,
      "INSERT INTO maglev_active_surfaces(user_id,device_id,lease_expires_at,updated_at) "
      "VALUES (?1,?2,?3,CURRENT_TIMESTAMP) "
      "ON CONFLICT(user_id) DO UPDATE SET "
      "device_id=excluded.device_id,"
      "lease_expires_at=excluded.lease_expires_at,"
      "updated_at=CURRENT_TIMESTAMP;");
  lease_statement.BindInt(1, user_id);
  lease_statement.BindText(2, device_id);
  lease_statement.BindText(3, lease_expires_at);
  lease_statement.StepDone();
  return json{{"status", "active_surface_updated"}, {"deviceId", device_id}};
}

json RevokeDevice(sqlite3* db, int user_id, const json& payload) {
  const auto device_id = RequiredString(payload, "deviceId");
  EnsureDeviceBelongsToUser(db, user_id, device_id);
  Statement revoke_statement(
      db,
      "UPDATE maglev_devices SET active = 0, revoked_at = CURRENT_TIMESTAMP, "
      "updated_at = CURRENT_TIMESTAMP WHERE user_id = ?1 AND device_id = ?2;");
  revoke_statement.BindInt(1, user_id);
  revoke_statement.BindText(2, device_id);
  revoke_statement.StepDone();
  Statement lease_statement(
      db,
      "DELETE FROM maglev_active_surfaces WHERE user_id = ?1 AND device_id = ?2;");
  lease_statement.BindInt(1, user_id);
  lease_statement.BindText(2, device_id);
  lease_statement.StepDone();
  return json{{"status", "revoked"}, {"deviceId", device_id}};
}

json SendRelayMessage(sqlite3* db, int user_id, const json& payload) {
  const auto message_id = RequiredString(payload, "messageId");
  const auto source_device_id = RequiredString(payload, "sourceDeviceId");
  const auto target_device_id = RequiredString(payload, "targetDeviceId");
  const auto payload_ciphertext = RequiredString(payload, "payloadCiphertext");
  EnsureDeviceBelongsToUser(db, user_id, source_device_id);
  EnsureDeviceBelongsToUser(db, user_id, target_device_id);
  Statement statement(
      db,
      "INSERT INTO maglev_relay_messages("
      "message_id,user_id,source_device_id,target_device_id,payload_ciphertext,expires_at"
      ") VALUES (?1,?2,?3,?4,?5,?6) "
      "ON CONFLICT(message_id) DO UPDATE SET "
      "payload_ciphertext=excluded.payload_ciphertext,"
      "expires_at=excluded.expires_at,"
      "delivered_at='';");
  statement.BindText(1, message_id);
  statement.BindInt(2, user_id);
  statement.BindText(3, source_device_id);
  statement.BindText(4, target_device_id);
  statement.BindText(5, payload_ciphertext);
  statement.BindText(6, payload.value("expiresAt", std::string{}));
  statement.StepDone();
  return json{{"status", "queued"}, {"messageId", message_id}};
}

json PollRelayMessages(sqlite3* db, int user_id, const json& payload) {
  const auto device_id = RequiredString(payload, "deviceId");
  EnsureDeviceBelongsToUser(db, user_id, device_id);
  const int limit = std::max(1, std::min(100, payload.value("limit", 20)));
  Statement statement(
      db,
      "SELECT message_id,source_device_id,target_device_id,payload_ciphertext,created_at,expires_at "
      "FROM maglev_relay_messages "
      "WHERE user_id = ?1 AND target_device_id = ?2 AND delivered_at = '' "
      "ORDER BY created_at ASC LIMIT ?3;");
  statement.BindInt(1, user_id);
  statement.BindText(2, device_id);
  statement.BindInt(3, limit);
  json messages = json::array();
  std::vector<std::string> message_ids;
  while (statement.StepRow()) {
    auto text = [&](int index) {
      const unsigned char* value = sqlite3_column_text(statement.raw(), index);
      return value == nullptr ? std::string{} : reinterpret_cast<const char*>(value);
    };
    const auto message_id = text(0);
    message_ids.push_back(message_id);
    messages.push_back(json{
        {"messageId", message_id},
        {"sourceDeviceId", text(1)},
        {"targetDeviceId", text(2)},
        {"payloadCiphertext", text(3)},
        {"createdAt", text(4)},
        {"expiresAt", text(5)},
    });
  }
  for (const auto& message_id : message_ids) {
    Statement mark_statement(
        db,
        "UPDATE maglev_relay_messages SET delivered_at = CURRENT_TIMESTAMP "
        "WHERE user_id = ?1 AND target_device_id = ?2 AND message_id = ?3;");
    mark_statement.BindInt(1, user_id);
    mark_statement.BindText(2, device_id);
    mark_statement.BindText(3, message_id);
    mark_statement.StepDone();
  }
  return json{{"status", "ok"}, {"messages", messages}};
}

json AckRelayMessages(sqlite3* db, int user_id, const json& payload) {
  const auto device_id = RequiredString(payload, "deviceId");
  EnsureDeviceBelongsToUser(db, user_id, device_id);
  if (!payload.contains("messageIds") || !payload.at("messageIds").is_array()) {
    throw std::invalid_argument("messageIds array is required");
  }
  int deleted = 0;
  for (const auto& message_id_json : payload.at("messageIds")) {
    if (!message_id_json.is_string() || message_id_json.get<std::string>().empty()) {
      continue;
    }
    Statement statement(
        db,
        "DELETE FROM maglev_relay_messages "
        "WHERE user_id = ?1 AND target_device_id = ?2 AND message_id = ?3;");
    statement.BindInt(1, user_id);
    statement.BindText(2, device_id);
    statement.BindText(3, message_id_json.get<std::string>());
    statement.StepDone();
    deleted += sqlite3_changes(db);
  }
  return json{{"status", "acked"}, {"deleted", deleted}};
}

}  // namespace

MaglevDeviceHttpService::MaglevDeviceHttpService(AuthSupportService& auth_support)
    : auth_support_(auth_support) {}

std::optional<HttpResponse> MaglevDeviceHttpService::HandleRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (!ShouldHandlePath(request.path)) {
    return std::nullopt;
  }

  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto plane_name = PlaneNameFromRequest(request);
    const auto authenticated =
        plane_name.has_value()
            ? auth_support_.AuthenticateProtectedPlaneRequest(
                  store,
                  request,
                  *plane_name)
            : auth_support_.AuthenticateControllerUserSession(store, request);
    if (!authenticated.has_value()) {
      return BuildJsonResponse(
          401,
          json{{"status", "unauthorized"}, {"message", "controller authentication required"}});
    }

    ScopedSqliteDb connection(db_path);
    sqlite3* db = connection.db;
    const int user_id = authenticated->first.id;
    if (request.path == "/api/v1/maglev/devices" && request.method == "GET") {
      return BuildJsonResponse(
          200,
          json{
              {"status", "ok"},
              {"devices", LoadDevices(db, user_id)},
              {"activeSurface", LoadActiveSurface(db, user_id)},
          });
    }
    if (request.path == "/api/v1/maglev/devices/register" && request.method == "POST") {
      return BuildJsonResponse(200, RegisterDevice(db, user_id, ParseJsonBody(request)));
    }
    if (request.path == "/api/v1/maglev/devices/presence" && request.method == "POST") {
      return BuildJsonResponse(200, UpdatePresence(db, user_id, ParseJsonBody(request)));
    }
    if (request.path == "/api/v1/maglev/devices/active" && request.method == "POST") {
      return BuildJsonResponse(200, UpdateActiveSurface(db, user_id, ParseJsonBody(request)));
    }
    if (request.path == "/api/v1/maglev/devices/revoke" && request.method == "POST") {
      return BuildJsonResponse(200, RevokeDevice(db, user_id, ParseJsonBody(request)));
    }
    if (request.path == "/api/v1/maglev/relay/send" && request.method == "POST") {
      return BuildJsonResponse(200, SendRelayMessage(db, user_id, ParseJsonBody(request)));
    }
    if (request.path == "/api/v1/maglev/relay/poll" && request.method == "POST") {
      return BuildJsonResponse(200, PollRelayMessages(db, user_id, ParseJsonBody(request)));
    }
    if (request.path == "/api/v1/maglev/relay/ack" && request.method == "POST") {
      return BuildJsonResponse(200, AckRelayMessages(db, user_id, ParseJsonBody(request)));
    }
    return BuildJsonResponse(405, json{{"status", "method_not_allowed"}});
  } catch (const std::invalid_argument& error) {
    return BuildJsonResponse(
        400,
        json{{"status", "bad_request"}, {"message", error.what()}, {"path", request.path}});
  } catch (const std::exception& error) {
    return BuildJsonResponse(
        500,
        json{{"status", "internal_error"}, {"message", error.what()}, {"path", request.path}});
  }
}

}  // namespace naim::controller
