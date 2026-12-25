#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/api/host/hostd_http_service.h"
#include "naim/api/host/hostd_http_support.h"
#include "naim/control/host/hostd_session_store.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_uploads.h"
#include "naim/runtime/runtime_status.h"
#include "naim/runtime/training_publication_control.h"
#include "naim/security/control_node_key.h"
#include "naim/security/crypto_utils.h"
#include "naim/security/host_session_protocol.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::HostdHttpService;
using naim::controller::HostdHttpSupport;

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string MakeTempDbPath(const std::string& test_name) {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root =
    fs::temp_directory_path() / ("naim-hostd-http-tests-" + std::to_string(suffix)) / test_name;
  std::error_code error;
  fs::remove_all(root, error);
  fs::create_directories(root);
  return (root / "controller.sqlite").string();
}

naim::controller::HostRegistryEventSink TestEventSink() {
  return [](naim::ControllerStore& store,
            const std::string& event_type,
            const std::string& message,
            const json& payload,
            const std::string& node_name,
            const std::string& severity) {
    store.AppendEvent(naim::EventRecord{
      0,
      "",
      node_name,
      "",
      std::nullopt,
      std::nullopt,
      "host-registry",
      event_type,
      severity,
      message,
      payload.dump(),
      "",
    });
  };
}

HttpResponse Send(
  const HostdHttpService& service,
  const std::string& db_path,
  HttpRequest request) {
  const auto response = service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
  Expect(response.has_value(), "hostd service should handle request " + request.path);
  return *response;
}

std::string
OpenSession(const HostdHttpService &service, const std::string &db_path,
            const std::string &node_name, const std::string &private_key_base64,
            const std::string &status_message, const bool force_rekey = false,
            const bool supports_session_resume = true,
            const std::string &client = std::string(32, 'a')) {
  const std::string nonce = naim::RandomTokenBase64(24);
  const std::string timestamp =
    std::to_string(std::chrono::system_clock::to_time_t(
      std::chrono::system_clock::now()));
  const std::string signed_message =
      naim::HostSessionOpenMessage(node_name, client, timestamp, nonce,
                                   force_rekey, supports_session_resume);
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/hostd/session/open";
  request.body =
      json{
          {"node_name", node_name},
          {"client_id", client},
          {"timestamp", timestamp},
          {"nonce", nonce},
          {"signature",
           naim::SignDetachedBase64(signed_message, private_key_base64)},
          {"force_rekey", force_rekey},
          {"supports_session_resume", supports_session_resume},
          {"status_message", status_message},
      }
          .dump();
  const auto response = Send(service, db_path, request);
  Expect(response.status_code == 200, "session open should succeed");
  const auto payload = json::parse(response.body);
  const std::string token = payload.value("session_token", std::string{});
  Expect(!token.empty(), "session open should return token");
  return token;
}

HttpRequest SessionOpenRequest(
  const std::string& node_name,
  const std::string& private_key_base64,
  const std::string& timestamp,
  const std::string& nonce) {
  const std::string client(32, 'a');
  const std::string signed_message = naim::HostSessionOpenMessage(
      node_name, client, timestamp, nonce, false, true);
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/hostd/session/open";
  request.body =
      json{
          {"node_name", node_name},
          {"client_id", client},
          {"timestamp", timestamp},
          {"nonce", nonce},
          {"signature",
           naim::SignDetachedBase64(signed_message, private_key_base64)},
      }
          .dump();
  return request;
}

HttpRequest EncryptedHostRequest(
  const std::string& path,
  const std::string& node_name,
  const std::string& session_token,
  const std::string& message_type,
  std::uint64_t sequence_number,
  const json& payload) {
  const auto envelope = naim::EncryptEnvelopeBase64(
    payload.dump(),
    session_token,
    "request\n" + message_type + "\n" + node_name + "\n" +
      std::to_string(sequence_number));
  HttpRequest request;
  request.method = "POST";
  request.path = path;
  request.headers["x-naim-host-session"] = session_token;
  request.headers["x-naim-host-node"] = node_name;
  request.body =
    json{
         {"encrypted", true},
         {"sequence_number", sequence_number},
         {"nonce", envelope.nonce_base64},
         {"ciphertext", envelope.ciphertext_base64},
         }.dump();
  return request;
}

json DecryptResponse(
  const HttpResponse& response,
  const std::string& node_name,
  const std::string& session_token,
  const std::string& message_type) {
  Expect(response.status_code == 200,
         "encrypted response should be HTTP 200: " +
             std::to_string(response.status_code) + " " + response.body);
  const auto payload = json::parse(response.body);
  Expect(payload.value("encrypted", false), "response should be encrypted");
  const auto sequence_number =
    payload.value("sequence_number", static_cast<std::uint64_t>(0));
  const naim::EncryptedEnvelope envelope{
                                         payload.value("nonce", std::string{}),
                                         payload.value("ciphertext", std::string{}),
                                         };
  const std::string decrypted = naim::DecryptEnvelopeBase64(
    envelope,
    session_token,
    "response\n" + message_type + "\n" + node_name + "\n" +
      std::to_string(sequence_number));
  return json::parse(decrypted);
}

void TestLongPollResponseUsesOriginalSessionToken() {
  const std::string db_path = MakeTempDbPath("long-poll-session-race");
  const std::string node_name = "buildhost";
  const auto keypair = naim::GenerateSigningKeypair();
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    naim::RegisteredHostRecord host;
    host.node_name = node_name;
    host.registration_state = "registered";
    host.onboarding_state = "completed";
    host.session_state = "disconnected";
    host.transport_mode = "out";
    host.execution_mode = "mixed";
    host.public_key_base64 = keypair.public_key_base64;
    host.capabilities_json = json::object().dump();
    store.UpsertRegisteredHost(host);
  }

  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const std::string stale_timestamp = std::to_string(
    std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()) - 300);
  const auto stale_response = Send(
    service,
    db_path,
    SessionOpenRequest(
      node_name, keypair.private_key_base64, stale_timestamp, naim::RandomTokenBase64(24)));
  Expect(stale_response.status_code == 403, "stale signed session open must be rejected");

  const std::string replay_timestamp = std::to_string(
    std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
  const auto replay_request = SessionOpenRequest(
    node_name, keypair.private_key_base64, replay_timestamp, naim::RandomTokenBase64(24));
  Expect(
    Send(service, db_path, replay_request).status_code == 200,
    "fresh signed session open should succeed");
  Expect(
    Send(service, db_path, replay_request).status_code == 409,
    "replayed host session nonce must be rejected");
  const std::string first_token =
    OpenSession(service, db_path, node_name, keypair.private_key_base64, "first");
  const std::string resumed_token =
    OpenSession(service, db_path, node_name, keypair.private_key_base64, "resume");
  Expect(resumed_token == first_token, "active host session should be resumed without rotation");
  const auto long_poll_request = EncryptedHostRequest(
    "/api/v1/hostd/assignments/next",
    node_name,
    first_token,
    "assignments/next",
    1,
    json{
         {"node_name", node_name},
         {"preferred_control_transport", "http-long-poll"},
         {"wait_ms", 1000},
         });

  std::promise<HttpResponse> response_promise;
  auto response_future = response_promise.get_future();
  std::thread long_poll_thread([&]() {
    response_promise.set_value(Send(service, db_path, long_poll_request));
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  const std::string second_token =
    OpenSession(service, db_path, node_name, keypair.private_key_base64, "second", true);
  Expect(second_token != first_token, "second session should rotate token");

  const auto response = response_future.get();
  long_poll_thread.join();
  const auto decrypted =
    DecryptResponse(response, node_name, first_token, "assignments/next");
  Expect(decrypted.value("node_name", std::string{}) == node_name,
         "long-poll response should decrypt with original token");
  Expect(decrypted.contains("assignment") && decrypted["assignment"].is_null(),
         "test should receive empty assignment response");

  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto host = store.LoadRegisteredHost(node_name);
  Expect(host.has_value(), "host should remain registered");
  naim::controller::HostdSessionStore sessions(db_path);
  const auto now =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  Expect(sessions.Authenticate(node_name, second_token, now).has_value() &&
             !sessions.Authenticate(node_name, first_token, now).has_value(),
         "late long-poll response must not reactivate the old client token");

  const std::string fresh_token =
      OpenSession(service, db_path, node_name, keypair.private_key_base64,
                  "fresh", false, false);
  const std::string next_fresh_token =
      OpenSession(service, db_path, node_name, keypair.private_key_base64,
                  "fresh-next", false, false);
  Expect(next_fresh_token != fresh_token,
         "clients that request a fresh session must receive a fresh sequence "
         "space");
}

void TestIndependentWorkerClientSessions() {
  const auto db = MakeTempDbPath("independent-client-sessions");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "buildhost";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto first = OpenSession(service, db, "buildhost", keys.private_key_base64,
                                 "control", false, true, std::string(32, 'a'));
  const auto second =
      OpenSession(service, db, "buildhost", keys.private_key_base64, "publication",
                  false, true, std::string(32, 'b'));
  Expect(first != second,
         "separate worker clients must have independent tokens");
  const auto heartbeat = [&](const std::string &token, int sequence) {
    return Send(service, db,
                EncryptedHostRequest("/api/v1/hostd/session/heartbeat", "buildhost",
                                     token, "session/heartbeat", sequence,
                                     json{{"node_name", "buildhost"}}));
  };
  (void)DecryptResponse(heartbeat(first, 1), "buildhost", first,
                        "session/heartbeat");
  (void)DecryptResponse(heartbeat(second, 1), "buildhost", second,
                        "session/heartbeat");
  Expect(heartbeat(first, 1).status_code == 409,
         "replay protection must remain local to each client");
  const auto now =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto active =
      *naim::controller::HostdSessionStore(db).Authenticate("buildhost", first, now);
  std::atomic<int> accepted{0};
  std::vector<std::thread> requests;
  for (int i = 0; i < 8; ++i)
    requests.emplace_back([&] {
      try {
        naim::controller::HostdSessionStore(db).ConsumeRequest(
            active, 100, now,
            naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(
                600));
        ++accepted;
      } catch (const std::exception &) {
      }
    });
  for (auto &request : requests)
    request.join();
  Expect(accepted == 1,
         "concurrent copies must consume a sequence exactly once");
  const auto persisted =
      naim::controller::HostdSessionStore(db).Authenticate("buildhost", first, now);
  Expect(persisted && persisted->request_sequence == 100,
         "accepted session counters must survive reopening the store");
  const auto rotated =
      OpenSession(service, db, "buildhost", keys.private_key_base64, "control rekey",
                  true, true, std::string(32, 'a'));
  Expect(rotated != first && heartbeat(first, 2).status_code == 403,
         "a retired client token must not authorize new requests");
  (void)DecryptResponse(heartbeat(second, 2), "buildhost", second,
                        "session/heartbeat");
  (void)DecryptResponse(heartbeat(rotated, 1), "buildhost", rotated,
                        "session/heartbeat");
  // The heartbeat gives the link address of the host for the plane links.
  const auto link_heartbeat = [&](int sequence, const std::string &address) {
    (void)DecryptResponse(
        Send(service, db,
             EncryptedHostRequest("/api/v1/hostd/session/heartbeat", "buildhost", rotated,
                                  "session/heartbeat", sequence,
                                  json{{"node_name", "buildhost"}, {"link_address", address}})),
        "buildhost", rotated, "session/heartbeat");
    return json::parse(store.LoadRegisteredHost("buildhost")->capabilities_json)
        .value("link_address", std::string{});
  };
  Expect(link_heartbeat(2, "10.102.0.2") == "10.102.0.2",
         "the heartbeat must store the link address");
  Expect(link_heartbeat(3, "127.0.0.1") == "10.102.0.2" &&
             link_heartbeat(4, "not an address") == "10.102.0.2",
         "the heartbeat must ignore a loopback or wrong link address");
  const auto foreign = Send(
      service, db,
      EncryptedHostRequest("/api/v1/hostd/assignments/next", "buildhost", second,
                           "assignments/next", 3,
                           json{{"node_name", "store01"}, {"wait_ms", 1000}}));
  Expect(foreign.status_code == 403,
         "a worker session must not claim another node's assignments");
  const auto proof = SessionOpenRequest("buildhost", keys.private_key_base64,
                                        std::to_string(std::time(nullptr)),
                                        naim::RandomTokenBase64(24));
  auto tampered = proof;
  auto body = json::parse(tampered.body);
  body["client_id"] = std::string(32, 'c');
  tampered.body = body.dump();
  Expect(Send(service, db, tampered).status_code == 403,
         "the signed proof must bind the client identifier");
  body = json::parse(proof.body);
  body["force_rekey"] = true;
  tampered.body = body.dump();
  Expect(Send(service, db, tampered).status_code == 403,
         "the signed proof must bind session rotation");
  const auto before_reset =
      *naim::controller::HostdSessionStore(db).Authenticate("buildhost", second,
                                                            now);
  auto reset = *store.LoadRegisteredHost("buildhost");
  reset.session_token.clear();
  store.UpsertRegisteredHost(reset);
  bool rejected = false;
  try {
    naim::controller::HostdSessionStore(db).UpdateHeartbeat(
        before_reset, "connected", "late heartbeat", now,
        naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600));
  } catch (const std::exception &) {
    rejected = true;
  }
  Expect(rejected && store.LoadRegisteredHost("buildhost")->session_token.empty(),
         "a late heartbeat must not restore a revoked node epoch");
  Expect(heartbeat(second, 4).status_code == 403 &&
             heartbeat(rotated, 2).status_code == 403,
         "node reset must revoke every client session");
}

// Registers a new node and opens a session, as the agent does. The answer has the
// fingerprint of the control node from the two responses.
std::pair<json, json> Onboard(const HostdHttpService& service, const std::string& db_path,
                              const std::string& node, const std::string& operator_value = "") {
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = node;
  host.registration_state = "provisioned";
  host.session_state = "disconnected";
  host.onboarding_key_hash = naim::ComputeSha256Hex("one-time-key");
  host.controller_public_key_fingerprint = operator_value;
  store.UpsertRegisteredHost(host);
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/hostd/register";
  request.body = json{{"node_name", node},
                      {"onboarding_key", "one-time-key"},
                      {"public_key_base64", keys.public_key_base64},
                      {"controller_public_key_fingerprint", "value-of-the-node"}}
                     .dump();
  const auto registration = Send(service, db_path, request);
  Expect(registration.status_code == 200, "the registration failed: " + registration.body);
  const auto session =
      Send(service, db_path,
           SessionOpenRequest(node, keys.private_key_base64, std::to_string(std::time(nullptr)),
                              naim::RandomTokenBase64(24)));
  Expect(session.status_code == 200, "the session failed: " + session.body);
  const auto opened = json::parse(session.body);
  Expect(store.LoadRegisteredHost(node)->session_state == "disconnected",
         "a session that the node did not accept shows a connected node");
  const std::string token = opened.at("session_token");
  (void)DecryptResponse(
      Send(service, db_path,
           EncryptedHostRequest("/api/v1/hostd/session/heartbeat", node, token,
                                "session/heartbeat", 1, json{{"node_name", node}})),
      node, token, "session/heartbeat");
  Expect(store.LoadRegisteredHost(node)->session_state == "connected",
         "the first heartbeat must show a connected node");
  return {json::parse(registration.body).at("controller_public_key_fingerprint"),
          opened.at("controller_public_key_fingerprint")};
}

void TestControlNodeGivesFingerprintOfItsKey() {
  const auto db_path = MakeTempDbPath("control-node-key");
  naim::controller::TelemetryLiveStore telemetry;
  const HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  Expect(Onboard(service, db_path, "no-key") == std::pair<json, json>(nullptr, ""),
         "a control node without a key must not repeat the value of the node");

  const auto key = naim::GenerateSigningKeypair().public_key_base64;
  const auto file = naim::ControlNodeKey::PublicKeyFile(fs::path(db_path).parent_path());
  fs::create_directories(file.parent_path());
  std::ofstream(file) << key << '\n';
  const json own = naim::ComputeKeyFingerprintHex(key);
  Expect(Onboard(service, db_path, "new") == std::pair(own, own),
         "a new node must get the fingerprint of the key of the control node");
  Expect(Onboard(service, db_path, "connected", "operator-value") ==
             std::pair<json, json>("operator-value", "operator-value"),
         "the value of the operator must stay");

  const auto started_in = fs::current_path();
  fs::current_path(fs::path(db_path).parent_path());
  const auto relative = Onboard(service, "controller.sqlite", "relative-path");
  fs::current_path(started_in);
  Expect(relative == std::pair(own, own), "a relative database path must find the same key");
}

void TestDamagedKeyOfControlNodeStopsNoNode() {
  const auto key = naim::GenerateSigningKeypair().public_key_base64;
  const auto write = [](const std::string& text) {
    return [text](const fs::path& file) { std::ofstream(file) << text; };
  };
  std::vector<std::pair<std::string, std::function<void(const fs::path&)>>> cases{
      {"empty", write("")},
      {"malformed", write("not a key\n")},
      {"short", write(naim::RandomTokenBase64(16) + "\n")},
      {"joined", write(key + "\n" + key + "\n")},
      {"folder", [](const fs::path& file) { fs::create_directories(file); }},
  };
  if (::geteuid() != 0) {  // root reads each file
    cases.emplace_back("unreadable", [&](const fs::path& file) {
      write(key)(file);
      fs::permissions(file, fs::perms::none);
    });
  }
  naim::controller::TelemetryLiveStore telemetry;
  const HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  std::ostringstream log;
  auto* const cerr_buffer = std::cerr.rdbuf(log.rdbuf());
  std::string failure;
  try {
    for (const auto& [name, damage] : cases) {
      const auto db_path = MakeTempDbPath("damaged-key-" + name);
      const auto root = fs::path(db_path).parent_path();
      fs::create_directories(root / "keys");
      damage(naim::ControlNodeKey::PublicKeyFile(root));
      Expect(Onboard(service, db_path, "node") == std::pair<json, json>(nullptr, ""),
             name + ": a node must get an empty fingerprint");
      bool refused = false;
      try {
        (void)naim::ControlNodeKey::Fingerprint(root);
      } catch (const std::exception&) {
        refused = true;
      }
      Expect(refused, name + ": an installation must refuse this key");
    }
  } catch (const std::exception& error) {
    failure = error.what();
  }
  std::cerr.rdbuf(cerr_buffer);
  Expect(failure.empty(), failure);
  const auto text = log.str();
  const auto first = text.find("the key of the control node is not usable");
  Expect(first != std::string::npos &&
             text.find("the key of the control node is not usable", first + 1) == std::string::npos,
         "the control node must log the damaged key one time: " + text);
}

void TestObservationUpdatesStoredStorageRoot() {
  const auto db_path = MakeTempDbPath("storage-root-update");
  const std::string node = "storage-test";
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = node;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "disconnected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.public_key_base64 = keys.public_key_base64;
  host.capabilities_json = json{{"storage_root", "/srv/previous"}}.dump();
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db_path, node, keys.private_key_base64, "test");
  naim::DiskTelemetrySnapshot disks;
  disks.source = "test";
  naim::DiskTelemetryRecord disk;
  disk.node_name = node;
  disk.disk_name = "storage-root";
  disk.mount_point = "/srv/current";
  disk.total_bytes = 1000ULL << 30;
  disk.free_bytes = 800ULL << 30;
  disks.items.push_back(disk);
  const auto response = Send(service, db_path, EncryptedHostRequest(
      "/api/v1/hostd/observations", node, token, "observations/upsert", 1,
      json{{"node_name", node}, {"status", "idle"},
           {"disk_telemetry_json", naim::SerializeDiskTelemetryJson(disks)}}));
  (void)DecryptResponse(response, node, token, "observations/upsert");
  const auto updated = store.LoadRegisteredHost(node);
  Expect(updated.has_value(), "registered host must remain present");
  Expect(json::parse(updated->capabilities_json).at("storage_root") == "/srv/current",
         "authenticated inventory must update the persisted storage root for model placement");
  Expect(updated->derived_role == "storage", "updated inventory must preserve eligibility");

  const auto heartbeat = EncryptedHostRequest(
      "/api/v1/hostd/session/heartbeat", node, token, "session/heartbeat", 2,
      json{{"node_name", node}});
  Expect(Send(service, db_path, heartbeat).status_code == 200,
         "the next encrypted heartbeat should succeed");
  const auto replay = Send(service, db_path, heartbeat);
  Expect(replay.status_code == 409,
         "a repeated sequence must remain rejected as a recoverable conflict");
  Expect(json::parse(replay.body).at("error").at("message") ==
             "stale or replayed host session request",
         "the backend must receive the session conflict instead of a redacted 500");
  Expect(
      naim::controller::HostdSessionStore(db_path)
              .Authenticate(
                  node, token,
                  naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp())
              ->request_sequence == 2,
      "a rejected replay must not change the accepted sequence");
}

void TestObservationAppliesDeclaredRoles() {
  const auto db_path = MakeTempDbPath("declared-roles");
  const std::string node = "declared-roles";
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = node;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "disconnected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db_path, node, keys.private_key_base64, "test");
  naim::DiskTelemetrySnapshot disks;
  naim::DiskTelemetryRecord disk;
  disk.node_name = node;
  disk.disk_name = "storage-root";
  disk.mount_point = "/srv/current";
  disk.total_bytes = 1000ULL << 30;
  disks.items.push_back(disk);
  int sequence = 0;
  const auto report = [&](const json& roles, int gpus) {
    naim::GpuTelemetrySnapshot gpu;
    for (int index = 0; index < gpus; ++index) {
      gpu.devices.emplace_back().gpu_device = std::to_string(index);
    }
    naim::CpuTelemetrySnapshot cpu;
    cpu.total_memory_bytes = 64ULL << 30;
    json body{{"node_name", node},
              {"status", "idle"},
              {"gpu_telemetry_json", naim::SerializeGpuTelemetryJson(gpu)},
              {"cpu_telemetry_json", naim::SerializeCpuTelemetryJson(cpu)},
              {"disk_telemetry_json", naim::SerializeDiskTelemetryJson(disks)}};
    if (!roles.is_null()) body["roles"] = roles;
    return Send(service, db_path,
                EncryptedHostRequest("/api/v1/hostd/observations", node, token,
                                     "observations/upsert", ++sequence, body))
        .status_code;
  };
  const auto expect = [&](const std::string& role, bool storage, const std::string& message) {
    const auto stored = *store.LoadRegisteredHost(node);
    Expect(stored.derived_role == role && stored.storage_role_enabled == storage,
           message + ": " + stored.derived_role);
  };
  Expect(report({"compute", "storage"}, 0) == 200, "a report with roles must be accepted");
  expect("storage", true, "a node without a GPU has only the role storage");
  Expect(report({"compute", "storage"}, 1) == 200, "a second report must be accepted");
  expect("compute", true, "a node with both roles has compute and the storage role");

  naim::controller::HostRegistryService registry(db_path, TestEventSink());
  registry.SetHostStorageRolePayload(node, false, std::nullopt);
  Expect(report({"compute", "storage"}, 1) == 200 && report({"compute", "storage"}, 0) == 200 &&
             report({"compute", "storage"}, 1) == 200,
         "the next reports must be accepted");
  expect("compute", false, "the choice of the operator must stay");
  Expect(report(nullptr, 1) == 200, "a report of an older node must be accepted");
  expect("compute", false, "the declared roles must stay");
  Expect(report({"storage"}, 1) == 200, "a new declaration must be accepted");
  expect("storage", true, "a node with a GPU can have only the role storage");
  Expect(report({"compute"}, 0) == 200, "a declaration without the hardware must be accepted");
  expect("ineligible", false, "a node must lose a role that it does not declare");
  Expect(report(json::array(), 0) == 200, "an empty declaration must be accepted");
  expect("storage", false, "a node without a declaration has the role of its hardware");
  Expect(report({"storage"}, 1) == 200, "a declaration after an empty one must be accepted");
  expect("storage", true, "the role storage must come back");
  Expect(report({"worker"}, 1) != 200, "an unknown role must be refused");
  expect("storage", true, "a refused report must change nothing");
}

void TestObservationPersistsTrainingProtocols() {
  const auto db_path = MakeTempDbPath("training-protocols");
  const std::string node = "training-worker";
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = node;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "disconnected";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token =
      OpenSession(service, db_path, node, keys.private_key_base64, "test");
  std::uint64_t sequence = 0;
  const auto send_body = [&](const json &body) {
    return Send(service, db_path,
                EncryptedHostRequest("/api/v1/hostd/observations", node, token,
                                     "observations/upsert", ++sequence, body));
  };
  const auto send = [&](const json &runtime) {
    return send_body({{"node_name", node},
                      {"status", "idle"},
                      {"runtime_capabilities", runtime}});
  };
  const json supported = {{"training_lora_pair", 1},
                          {"training_groups", 1},
                          {"training_groups_tls", 1},
                          {"training_input_cache", 2},
                          {"training_executor", 1},
                          {"training_budget", 1},
                          {"training_artifact_files", 1},
                          {"training_workspace_release", 1},
                          {"training_unpublished_work_release", 1},
                          {"training_artifact_cleanup", 1},
                          {"training_workspace_inspection", 1},
                          {"reader_checkpoint_comparison", 1},
                          {"training_credentials", 1},
                          {"training_storage_browser", 1},
                          {"training_upload", 1}};
  auto advertised = supported;
  advertised["unknown_protocol"] = 1;
  (void)DecryptResponse(send(advertised), node, token, "observations/upsert");
  const auto stored = [&]() {
    return json::parse(store.LoadRegisteredHost(node)->capabilities_json)
        .at("runtime_capabilities");
  };
  Expect(stored() == supported, "all supported Training protocols must reach "
                                "scheduling and source browsing");
  for (const auto *key :
       {"training_executor", "training_lora_pair", "training_groups",
        "training_groups_tls", "reader_checkpoint_comparison",
        "training_credentials", "training_storage_browser", "training_upload",
        "training_budget", "training_artifact_files",
        "training_workspace_release", "training_unpublished_work_release",
        "training_artifact_cleanup", "training_input_cache",
        "training_workspace_inspection"}) {
    const int unsupported =
        std::string_view(key) == "training_input_cache" ? 3 : 2;
    for (const auto &invalid :
         json::array({-1, unsupported, 0.5, true, "1", nullptr})) {
      auto malformed = supported;
      malformed[key] = invalid;
      Expect(send(malformed).status_code != 200,
             "invalid protocol versions must be rejected");
      Expect(stored() == supported,
             "invalid inventory must not replace accepted capabilities");
    }
  }
  Expect(send(json::array()).status_code != 200,
         "runtime capabilities must be an object");
  (void)DecryptResponse(send(json::object()), node, token,
                        "observations/upsert");
  for (const auto &version : stored())
    Expect(
        version == 0,
        "a worker that no longer reports a protocol must lose that capability");

  const auto program = [&]() {
    return json::parse(store.LoadRegisteredHost(node)->capabilities_json)
        .at("program");
  };
  Expect(program() == "hostd",
         "a node that does not report its program runs an earlier hostd");
  Expect(send_body({{"node_name", node}, {"program", "naim-cli"}}).status_code ==
                 200 &&
             program() == "naim-cli",
         "the control node must know the program of the node");
  Expect(send_body({{"node_name", node}}).status_code == 200 &&
             program() == "hostd",
         "the change back to an earlier hostd must be visible");
}

void TestTrainingUploadRequiresBoundEncryptedSession() {
  const auto db = MakeTempDbPath("training-upload-session");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "store01";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.public_key_base64 = keys.public_key_base64;
  host.storage_role_enabled = true;
  host.capabilities_json = json{{"storage_root", (fs::path(db).parent_path() / "storage").string()},
                                {"runtime_capabilities", {{"training_upload", 1}}}}.dump();
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, "store01", keys.private_key_base64, "upload check");
  json upload;
  {
    naim::controller::TrainingUploads uploads(store, db);
    upload = uploads.Create(42, {{"file_name", "data.jsonl"}, {"size_bytes", 4ULL}, {"node_name", "store01"}});
  }
  const std::string path = "/api/v1/hostd/training-uploads/exchange";
  const json input = {{"upload_id", upload.at("id")}, {"assignment_id", upload.at("assignment_id")}};
  HttpRequest plain;
  plain.method = "POST"; plain.path = path; plain.body = input.dump();
  Expect(Send(service, db, plain).status_code == 403, "an anonymous caller reached upload bytes");
  plain.headers["x-naim-host-node"] = "store01";
  plain.headers["x-naim-host-session"] = token;
  Expect(Send(service, db, plain).status_code == 403, "file transfer accepted an unencrypted host request");
  const auto claimed = store.ClaimNextHostAssignment("store01");
  Expect(claimed && claimed->id == upload.at("assignment_id"), "the upload receiver was not claimed");
  const auto request = EncryptedHostRequest(path, "store01", token, "training-uploads/exchange", 1, input);
  const auto result = DecryptResponse(Send(service, db, request), "store01", token, "training-uploads/exchange");
  Expect(result.at("state") == "pending", "the assigned encrypted receiver did not reach its upload");
  Expect(Send(service, db, request).status_code == 409, "a replayed upload request was accepted");
  const auto other_keys = naim::GenerateSigningKeypair();
  host.node_name = "another-storage"; host.public_key_base64 = other_keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  const auto other_token = OpenSession(service, db, host.node_name, other_keys.private_key_base64, "other receiver");
  Expect(Send(service, db, EncryptedHostRequest(path, host.node_name, other_token, "training-uploads/exchange", 1, input)).status_code == 404,
         "another registered node reached the upload session");
}

void TestTrainingBudgetRequiresClaimedBoundEncryptedSession() {
  const auto db = MakeTempDbPath("training-budget-session");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "training-worker";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, host.node_name,
                                 keys.private_key_base64, "GPU lease test");
  naim::controller::TrainingBudgetLedger ledger(db);
  const auto budget = ledger.Create("Shared GPU test", 1, 1, 1);
  const auto lease = ledger.Reserve(budget.at("id"), "attempt-1", "run", "job",
                                    host.node_name, 1, 60000);
  naim::HostAssignment assignment;
  assignment.node_name = host.node_name;
  assignment.plane_name = "training:job";
  assignment.assignment_type = "model-training-run";
  assignment.desired_state_json = json{
      {"job_id", "job"},
      {"training_config",
       {{"gpu_lease_id", lease.at("id")},
        {"experiment_budget_id", budget.at("id")},
        {"gpu_ids",
         json::array({"0"})}}}}.dump();
  store.EnqueueHostAssignments({assignment});
  const auto id = store.LoadHostAssignments(host.node_name).front().id;
  const std::string path = "/api/v1/hostd/training-budget/exchange";
  json input = {{"action", "activate"},
                {"assignment_id", id},
                {"lease_id", lease.at("id")}};
  HttpRequest plain;
  plain.method = "POST";
  plain.path = path;
  plain.headers = {{"x-naim-host-token", token}};
  plain.body = input.dump();
  Expect(Send(service, db, plain).status_code == 403,
         "a plaintext request activated a GPU lease");
  std::uint64_t sequence = 0;
  const auto exchange = [&](const json &value) {
    return Send(service, db,
                EncryptedHostRequest(path, host.node_name, token,
                                     "training-budget/exchange", ++sequence,
                                     value));
  };
  Expect(exchange(input).status_code == 409,
         "a pending assignment activated a GPU lease");
  Expect(store.ClaimNextHostAssignment(host.node_name).has_value(),
         "test worker did not claim its assignment");
  const auto request =
      EncryptedHostRequest(path, host.node_name, token,
                           "training-budget/exchange", ++sequence, input);
  const auto activated =
      DecryptResponse(Send(service, db, request), host.node_name, token,
                      "training-budget/exchange");
  Expect(activated.at("lease").at("assignment_id") == id,
         "the GPU lease did not bind its assignment");
  Expect(Send(service, db, request).status_code == 409,
         "a GPU activation replay was accepted");
  const auto deadline = activated.at("lease").at("deadline_ms");
  const auto repeated = DecryptResponse(exchange(input), host.node_name, token,
                                        "training-budget/exchange");
  Expect(repeated.at("lease").at("deadline_ms") == deadline,
         "an activation retry extended GPU time");
  auto wrong = input;
  wrong["lease_id"] = "other";
  Expect(exchange(wrong).status_code == 404,
         "an unrelated lease reached the assignment");
  const auto other_keys = naim::GenerateSigningKeypair();
  host.node_name = "another-worker";
  host.public_key_base64 = other_keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  const auto other_token =
      OpenSession(service, db, host.node_name, other_keys.private_key_base64,
                  "foreign worker");
  Expect(Send(service, db,
              EncryptedHostRequest(path, host.node_name, other_token,
                                   "training-budget/exchange", 1, input))
                 .status_code == 404,
         "another worker reached the GPU lease");
  host.node_name = "training-worker";
  input["action"] = "observe";
  input["gpu_ms"] = "1000";
  Expect(exchange(input).status_code == 422,
         "a noninteger allocation duration was accepted");
  input["gpu_ms"] = 1000;
  (void)DecryptResponse(exchange(input), host.node_name, token,
                        "training-budget/exchange");
  input["action"] = "settle";
  input["receipt_id"] = "worker/assignment/final";
  (void)DecryptResponse(exchange(input), host.node_name, token,
                        "training-budget/exchange");
  (void)DecryptResponse(exchange(input), host.node_name, token,
                        "training-budget/exchange");
  Expect(ledger.Read(budget.at("id")).at("used_gpu_ms") == 1000,
         "a GPU receipt retry charged twice");
  input["gpu_ms"] = 2000;
  Expect(exchange(input).status_code == 409,
         "a different final receipt replaced confirmed use");
  input["action"] = "release_unstarted";
  input["gpu_ms"] = 0;
  Expect(exchange(input).status_code == 409,
         "an unstarted receipt replaced a charged final receipt");

  const auto never_started = ledger.Reserve(budget.at("id"), "attempt-2", "run",
                                             "job-2", host.node_name, 1, 60000);
  auto desired = json::parse(assignment.desired_state_json);
  desired["job_id"] = "job-2";
  desired["training_config"]["gpu_lease_id"] = never_started.at("id");
  assignment.desired_state_json = desired.dump();
  assignment.plane_name = "training:job-2";
  store.EnqueueHostAssignments({assignment});
  const auto second = store.ClaimNextHostAssignment(host.node_name);
  Expect(second.has_value(), "the unstarted assignment was not claimed");
  const json unstarted = {{"action", "release_unstarted"},
                          {"assignment_id", second->id},
                          {"lease_id", never_started.at("id")},
                          {"gpu_ms", 0}, {"receipt_id", "never-launched"}};
  auto invalid = unstarted;
  invalid["gpu_ms"] = 1;
  Expect(exchange(invalid).status_code == 422,
         "an unstarted receipt reported nonzero GPU use");
  const auto returned = DecryptResponse(exchange(unstarted), host.node_name, token,
                                         "training-budget/exchange");
  Expect(returned.at("lease").at("charged_gpu_ms") == 0 &&
             returned.at("lease").at("state") == "settled" &&
             returned.at("lease").at("assignment_id") == second->id,
         "a bound encrypted unstarted receipt did not return its reservation");
  Expect(exchange(unstarted).status_code == 200,
         "an unstarted GPU receipt could not be retried");
}

void TestStorageRelativeTransferTicket() {
  const auto db = MakeTempDbPath("relative-file-transfer");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "reader";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  host.capabilities_json = json{{"storage_root", "/srv/source"}}.dump();
  store.UpsertRegisteredHost(host);
  auto source = host;
  source.node_name = "store01";
  source.session_state = "connected";
  source.storage_role_enabled = true;
  store.UpsertRegisteredHost(source);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token =
      OpenSession(service, db, host.node_name, keys.private_key_base64,
                  "relative file fixture");
  OpenSession(service, db, source.node_name, keys.private_key_base64,
              "storage fixture");
  naim::HostPeerLinkRecord link;
  link.observer_node_name = host.node_name;
  link.peer_node_name = source.node_name;
  link.peer_endpoint = "http://127.0.0.1:47002";
  link.tcp_reachable = true;
  link.last_probe_at =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertHostPeerLink(link);
  std::swap(link.observer_node_name, link.peer_node_name);
  store.UpsertHostPeerLink(link);
  naim::HostAssignment job;
  job.node_name = host.node_name;
  job.plane_name = "training:inputs";
  job.assignment_type = "model-training-run";
  const json input{{"storage_node_name", source.node_name},
                   {"manifest_source_path", "/srv/source/training/a.bin"},
                   {"payload_source_path", "/srv/source/training/b.bin"},
                   {"payload_kind", "file"}};
  job.desired_state_json = json{{"controller_workflow_inputs", true},
                               {"training_config", {{"executor_files", {input}}}}}.dump();
  store.EnqueueHostAssignments({job});
  const auto claim = store.ClaimNextHostAssignment(job.node_name);
  Expect(claim.has_value(), "claim training inputs");
  std::uint64_t sequence = 0;
  const auto exchange = [&](const json &paths) {
    return Send(service, db,
                EncryptedHostRequest("/api/v1/hostd/file-transfer-tickets",
                                     host.node_name, token,
                                     "file-transfer-tickets/create", ++sequence,
                                     {{"source_node_name", source.node_name},
                                      {"requester_assignment_id", claim->id},
                                      {"source_paths", paths}}));
  };
  const auto issued = DecryptResponse(
      exchange(json::array({"training/a.bin", "/srv/source/training/b.bin"})),
      host.node_name, token, "file-transfer-tickets/create");
  Expect(issued.at("status") == "issued" &&
             issued.at("source_paths") ==
                 json::array({"/srv/source/training/a.bin",
                              "/srv/source/training/b.bin"}),
         "relative storage paths did not resolve from the registered source");
  const auto record = store.LoadFileTransferTicket(issued.at("ticket_id"));
  Expect(record && json::parse(record->source_paths_json) ==
                       issued.at("source_paths"),
         "the issued ticket did not bind the resolved paths");
  for (const auto &paths : json::array(
           {json::array(), json::array({"../private/key"}),
            json::array({"training/../a"}), json::array({"./a"}),
            json::array({"/etc/passwd"}), json::array({"/srv/source-other/a"}),
            json::array({"a\\b"}), json::array({std::string("a\0b", 3)}),
            json::array({42}), json::array({nullptr}), json("training/a")}))
    Expect(exchange(paths).status_code == 400,
           "an invalid or unbounded source path obtained a transfer ticket");
  auto too_many = json::array();
  for (int i = 0; i < 257; ++i)
    too_many.push_back("training/" + std::to_string(i));
  Expect(exchange(too_many).status_code == 400,
         "too many source paths obtained a transfer ticket");
  source = *store.LoadRegisteredHost(source.node_name);
  source.session_state = "disconnected";
  store.UpsertRegisteredHost(source);
  Expect(exchange(json::array({"training/a"})).status_code == 400,
         "a disconnected source obtained a storage transfer ticket");
}

void TestImageTransferTicket() {
  const auto db = MakeTempDbPath("image-transfer");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "gpu02";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  const auto source_keys = naim::GenerateSigningKeypair();
  auto source = host;
  source.public_key_base64 = source_keys.public_key_base64;
  source.node_name = "gpu01";
  source.session_state = "connected";
  store.UpsertRegisteredHost(source);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token =
      OpenSession(service, db, host.node_name, keys.private_key_base64, "image requester");
  OpenSession(service, db, source.node_name, source_keys.private_key_base64, "image source");
  std::uint64_t sequence = 0;
  const auto request = [&](const std::string &source_node, const std::string &image) {
    return Send(service, db,
                EncryptedHostRequest("/api/v1/hostd/image-transfer-tickets",
                                     host.node_name, token,
                                     "image-transfer-tickets/create", ++sequence,
                                     {{"source_node_name", source_node},
                                      {"image", image}}));
  };
  const std::string image =
      "localhost:5000/naim/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf-vulkan-amd64";
  Expect(DecryptResponse(request(source.node_name, image), host.node_name, token,
                         "image-transfer-tickets/create")
                 .at("status") == "not_available",
         "an image ticket was issued without a direct peer link");
  naim::HostPeerLinkRecord link;
  link.observer_node_name = host.node_name;
  link.peer_node_name = source.node_name;
  link.peer_endpoint = "http://127.0.0.1:29999/not-an-endpoint";
  link.tcp_reachable = true;
  link.last_probe_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertHostPeerLink(link);
  std::swap(link.observer_node_name, link.peer_node_name);
  store.UpsertHostPeerLink(link);
  Expect(DecryptResponse(request(source.node_name, image), host.node_name, token,
                         "image-transfer-tickets/create")
                 .at("status") == "not_available",
         "a direct link with a malformed endpoint received an image ticket");
  std::swap(link.observer_node_name, link.peer_node_name);
  link.peer_endpoint = "http://127.0.0.1:29999";
  store.UpsertHostPeerLink(link);
  const auto issued = DecryptResponse(request(source.node_name, image), host.node_name,
                                      token, "image-transfer-tickets/create");
  Expect(issued.at("status") == "issued" &&
             !issued.at("ticket_id").get<std::string>().empty() &&
             issued.at("requester_node_name") == host.node_name &&
             issued.at("source_node_name") == source.node_name &&
             issued.at("source_public_key_base64") == source_keys.public_key_base64 &&
             issued.at("image") == image &&
             issued.at("source_endpoint") == "http://127.0.0.1:29999",
         "the image ticket response did not bind the requester, source, image and endpoint");
  const auto record = store.LoadFileTransferTicket(issued.at("ticket_id"));
  Expect(record && record->requester_node_name == host.node_name &&
             record->source_node_name == source.node_name &&
             json::parse(record->source_paths_json) ==
                 json::array({"naim-image:" + image}),
         "the image ticket did not bind only the requested image");
  for (const auto &bad :
       {"localhost:5000/naim/hostd:latest", "docker.io/library/busybox:f4a823e",
        "/var/lib/naim/secret"})
    Expect(request(source.node_name, bad).status_code == 400,
           "a mutable or foreign image obtained an image ticket");
  Expect(request(host.node_name, image).status_code == 400 &&
             request("unknown-node", image).status_code == 400,
         "an image ticket was issued for the requester itself or an unknown host");
  auto offline = source;
  offline.node_name = "offline-node";
  offline.session_state = "disconnected";
  store.UpsertRegisteredHost(offline);
  link.observer_node_name = host.node_name;
  link.peer_node_name = offline.node_name;
  store.UpsertHostPeerLink(link);
  std::swap(link.observer_node_name, link.peer_node_name);
  store.UpsertHostPeerLink(link);
  Expect(request(offline.node_name, image).status_code == 400,
         "an image ticket was issued for a host without a session");
}

void TestExpiredTicketsAreRemoved() {
  const auto db = MakeTempDbPath("expired-tickets");
  naim::ControllerStore store(db);
  store.Initialize();
  const auto transfer = [](const std::string &id, const std::string &expires_at) {
    naim::FileTransferTicketRecord ticket;
    ticket.ticket_id = id;
    ticket.source_node_name = "store01";
    ticket.requester_node_name = "worker";
    ticket.expires_at = expires_at;
    return ticket;
  };
  const auto upload = [](const std::string &id, const std::string &expires_at) {
    naim::FileUploadTicketRecord ticket;
    ticket.ticket_id = id;
    ticket.target_node_name = "store01";
    ticket.uploader_node_name = "worker";
    ticket.target_relative_path = "training/a.bin";
    ticket.expires_at = expires_at;
    return ticket;
  };
  store.InsertFileTransferTicket(transfer("old-transfer", "2000-01-01 00:00:00"));
  store.InsertFileTransferTicket(transfer("live-transfer", "2999-01-01 00:00:00"));
  store.InsertFileTransferTicket(transfer("new-transfer", "2999-01-01 00:00:00"));
  Expect(!store.LoadFileTransferTicket("old-transfer") &&
             store.LoadFileTransferTicket("live-transfer") &&
             store.LoadFileTransferTicket("new-transfer"),
         "a new transfer ticket did not remove only the expired tickets");
  store.InsertFileUploadTicket(upload("old-upload", "2000-01-01 00:00:00"));
  store.InsertFileUploadTicket(upload("live-upload", "2999-01-01 00:00:00"));
  store.InsertFileUploadTicket(upload("new-upload", "2999-01-01 00:00:00"));
  Expect(!store.LoadFileUploadTicket("old-upload") &&
             store.LoadFileUploadTicket("live-upload") &&
             store.LoadFileUploadTicket("new-upload"),
         "a new upload ticket did not remove only the expired tickets");
}

void TestEmptyFileUploadTicket() {
  const auto db = MakeTempDbPath("empty-file-upload");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "uploader";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  auto target = host;
  target.node_name = "store01";
  target.storage_role_enabled = true;
  store.UpsertRegisteredHost(target);
  naim::HostPeerLinkRecord link;
  link.observer_node_name = "uploader";
  link.peer_node_name = "store01";
  link.peer_endpoint = "http://127.0.0.1:47001";
  link.tcp_reachable = true;
  link.last_probe_at =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertHostPeerLink(link);
  link.observer_node_name = "store01";
  link.peer_node_name = "uploader";
  store.UpsertHostPeerLink(link);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, "uploader",
                                 keys.private_key_base64, "empty file fixture");
  const std::string path = "/api/v1/hostd/file-upload-tickets";
  naim::ModelTrainingJobRecord job;
  job.id = "publication-control";
  job.node_name = "uploader";
  job.status = "running";
  job.training_config_json = "{}";
  store.UpsertModelTrainingJob(job);
  naim::HostAssignment assignment;
  assignment.node_name = job.node_name;
  assignment.assignment_type = "model-training-run";
  assignment.plane_name = "training:" + job.id;
  const json publication{{"node_name", "store01"}, {"format", "files-v2"},
                         {"relative_root", "training/jobs"}};
  assignment.desired_state_json =
      json{{"job_id", job.id},
           {"training_config", {{"storage_publication", publication}}}}.dump();
  store.EnqueueHostAssignments({assignment});
  const auto claimed = store.ClaimNextHostAssignment(job.node_name);
  Expect(claimed.has_value(), "publication fixture was not claimed");
  json input = {{"assignment_id", claimed->id}, {"target_node_name", "store01"},
                {"target_relative_path", "training/artifacts/v2/" + std::string(64, 'a') + "/payload/empty.jsonl"},
                {"sha256", naim::ComputeSha256Hex("")},
                {"size_bytes", 0}};
  std::uint64_t sequence = 0;
  const auto exchange = [&](const json &body) {
    return Send(service, db,
                EncryptedHostRequest(path, "uploader", token,
                                     "file-upload-tickets/create", ++sequence,
                                     body));
  };
  const auto issued = DecryptResponse(exchange(input), "uploader", token,
                                      "file-upload-tickets/create");
  Expect(issued.at("status") == "issued" && issued.at("size_bytes") == 0,
         "a real zero-byte file could not obtain a scoped upload ticket");
  for (const auto &invalid :
       json::array({-1, true, 0.5, "0", nullptr,
                    std::numeric_limits<std::uint64_t>::max()})) {
    input["size_bytes"] = invalid;
    Expect(exchange(input).status_code == 400,
           "an invalid file size obtained an upload ticket");
  }
  input.erase("size_bytes");
  Expect(exchange(input).status_code == 400,
         "a missing file size became an implicit empty upload");
  const auto before = store.LoadHostAssignment(claimed->id)->progress_json;
  const auto poll_response = [&](bool saving_completed_work = false) {
    const auto message = "assignments/" + std::to_string(claimed->id) + "/progress";
    return DecryptResponse(
        Send(service, db,
             EncryptedHostRequest(
                 "/api/v1/hostd/" + message, job.node_name, token, message,
                 ++sequence,
                 json{{"control_poll", true},
                      {"saving_completed_work", saving_completed_work}})),
        job.node_name, token, message);
  };
  const auto poll = [&](bool saving_completed_work = false) {
    return poll_response(saving_completed_work).at("continue");
  };
  Expect(poll() == true, "running work could not publish checked files");
  Expect(store.LoadHostAssignment(claimed->id)->progress_json == before,
         "a publication control poll overwrote progress or the compute report");
  job.status = "stopping";
  store.UpsertModelTrainingJob(job);
  Expect(poll(true) == false,
         "a stop authorized saving without a finished compute receipt");
  const json exported = {{"job_id", job.id},
                         {"assignment_id", claimed->id},
                         {"status", "finalizing"},
                         {"stop_reason", "operator_stop"},
                         {"outputs", {{"unchecked", "not ready"}}}};
  for (const auto &field : {"job_id", "assignment_id", "status"}) {
    auto wrong = exported;
    wrong.erase(field);
    Expect(naim::TrainingExportReceipt(wrong, job.id, claimed->id, 0).is_null(),
           "an unbound export authorized result verification");
  }
  Expect(
      naim::TrainingExportReceipt(exported, job.id, claimed->id, 1).is_null(),
      "a failed process authorized result verification");
  const auto receipt =
      naim::TrainingExportReceipt(exported, job.id, claimed->id, 0);
  Expect(!receipt.contains("outputs"),
         "unchecked exports appeared in the compute receipt");
  store.UpdateHostAssignmentProgress(
      claimed->id, json{{"phase", "finalizing"}, {"report", receipt}}.dump());
  Expect(poll(true) == true && poll() == false,
         "a clean stopped export could not enter CPU verification");
  job.status = "running";
  store.UpsertModelTrainingJob(job);
  const json retained = {{"job_id", job.id},
                         {"assignment_id", claimed->id},
                         {"status", "publishing"},
                         {"compute_status", "completed"},
                         {"elapsed_seconds", 10}};
  store.UpdateHostAssignmentProgress(
      claimed->id, json{{"phase", "publishing"}, {"report", retained}}.dump());
  const auto message =
      "assignments/" + std::to_string(claimed->id) + "/progress";
  const auto tick = DecryptResponse(
      Send(service, db,
           EncryptedHostRequest("/api/v1/hostd/" + message, job.node_name,
                                token, message, ++sequence,
                                json{{"phase", "publishing"},
                                     {"event_kind", "metrics"},
                                     {"files_done", 3}})),
      job.node_name, token, message);
  const auto progress =
      json::parse(store.LoadHostAssignment(claimed->id)->progress_json);
  Expect(tick.at("updated") == true && progress.at("report") == retained &&
             progress.at("files_done") == 3,
         "publication measurements erased the retained compute receipt");
  auto final_report = retained;
  final_report["status"] = "completed";
  store.UpdateHostAssignmentProgress(
      claimed->id,
      json{{"phase", "completed"}, {"report", final_report}}.dump());
  Expect(
      json::parse(store.LoadHostAssignment(claimed->id)->progress_json)
              .at("report") == final_report,
      "a publication result could not replace its retained in-flight receipt");
  job.status = "stopping";
  store.UpsertModelTrainingJob(job);
  Expect(poll() == false, "input preparation ignored the operator stop");
  Expect(poll(true) == true,
         "stop and save rejected finished, bound compute results");
  for (const auto &field : {"job_id", "assignment_id", "compute_status"}) {
    auto unbound = retained;
    unbound.erase(field);
    store.UpdateHostAssignmentProgress(claimed->id,
                                       json{{"report", unbound}}.dump());
    Expect(poll(true) == false,
           "an unbound report authorized saving after stop");
  }
  store.UpdateHostAssignmentProgress(claimed->id,
                                     json{{"report", retained}}.dump());
  job.status = "failed";
  store.UpsertModelTrainingJob(job);
  Expect(poll(true) == false, "a failed job retained publication permission");
  job.status = "running";
  store.UpsertModelTrainingJob(job);
  store.UpdateHostAssignmentProgress(claimed->id,
                                     json{{"report", final_report}}.dump());
  Expect(poll_response(true).at("closed") == false,
         "an active assignment closed before its terminal transition");
  store.UpdateHostAssignmentStatus(claimed->id, naim::HostAssignmentStatus::Applied);
  const auto closed_poll = poll_response(true);
  Expect(closed_poll.at("continue") == false,
         "an already finished assignment continued publication");
  Expect(closed_poll.at("closed") == true,
         "a finished assignment did not confirm its closure");
  auto closed = *store.LoadHostAssignment(claimed->id);
  closed.status = naim::HostAssignmentStatus::Failed;
  Expect(naim::TrainingAssignmentClosed(closed),
         "a failed assignment with its final receipt stayed open");
  for (const auto status : {naim::HostAssignmentStatus::Pending,
                            naim::HostAssignmentStatus::Claimed,
                            naim::HostAssignmentStatus::Superseded}) {
    closed.status = status;
    Expect(!naim::TrainingAssignmentClosed(closed),
           "an assignment without a confirmed outcome closed");
  }
  closed.status = naim::HostAssignmentStatus::Failed;
  const json changes = {{"job_id", "other-job"},
                        {"assignment_id", claimed->id + 1},
                        {"status", "publishing"}};
  for (const auto &[field, value] : changes.items()) {
    auto other = final_report;
    other[field] = value;
    closed.progress_json = json{{"report", other}}.dump();
    Expect(!naim::TrainingAssignmentClosed(closed),
           "an unbound or unfinished receipt closed an assignment");
  }
  closed.progress_json = "{}";
  Expect(!naim::TrainingAssignmentClosed(closed),
         "a lost lease without a final receipt closed an assignment");
}

void TestTrainingPublicationRetryKeepsHttpProgress() {
  const auto db = MakeTempDbPath("training-publication-retry");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "compute";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::ModelTrainingJobRecord job;
  job.id = "publication-retry";
  job.node_name = host.node_name;
  job.status = "running";
  store.UpsertModelTrainingJob(job);
  naim::HostAssignment assignment;
  assignment.node_name = host.node_name;
  assignment.plane_name = "training:" + job.id;
  assignment.assignment_type = "model-training-run";
  assignment.desired_state_json = json{{"job_id", job.id}}.dump();
  store.EnqueueHostAssignments({assignment});

  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, host.node_name, keys.private_key_base64,
                                 "training publication retry");
  std::uint64_t sequence = 0;
  const auto request = [&](const std::string &message, const json &body) {
    return DecryptResponse(
        Send(service, db,
             EncryptedHostRequest("/api/v1/hostd/" + message, host.node_name,
                                  token, message, ++sequence, body)),
        host.node_name, token, message);
  };
  const auto claim = [&] {
    return request("assignments/next",
                   {{"node_name", host.node_name},
                    {"preferred_control_transport", "http-long-poll"},
                    {"wait_ms", 1000}})
        .at("assignment");
  };
  const auto first = claim();
  Expect(first.at("attempt_count") == 1 && !first.at("progress").contains("report"),
         "first training claim should start without a publication report");
  const auto id = first.at("id").get<int>();
  const auto action = "assignments/" + std::to_string(id) + "/";
  const json report = {{"job_id", job.id},
                       {"assignment_id", id},
                       {"status", "publishing"},
                       {"compute_status", "completed"},
                       {"elapsed_seconds", 10},
                       {"storage_publication",
                        {{"status", "failed"}, {"retry_pending", true}}}};
  const auto progress = request(action + "progress",
                                {{"phase", "publishing"}, {"report", report}});
  Expect(progress.at("updated") == true,
         "worker could not report a publication failure");
  const auto failed = request(action + "failed",
                              {{"status_message", "Storage is unavailable."},
                               {"retry", true}});
  Expect(failed.at("updated") == true && failed.at("retry") == true,
         "HTTP did not queue the publication retry");
  const auto retry = claim();
  Expect(retry.at("id") == id && retry.at("status") == "claimed" &&
             retry.at("attempt_count") == 2 &&
             retry.at("progress").at("report") == report,
         "HTTP claim lost the retained publication report");
  naim::HostAssignment received;
  received.id = retry.at("id").get<int>();
  received.assignment_type = retry.at("assignment_type").get<std::string>();
  received.desired_state_json = retry.at("desired_state_json").get<std::string>();
  received.progress_json = retry.at("progress").dump();
  Expect(naim::HasTrainingPublicationProgress(received),
         "the HTTP claim did not carry the fields for a publication-only retry");
}

// Progress reports from hostd must not replace an operator stop. The stopped
// assignment gives a stopped job that can be resumed, not a failed job.
void TestModelDownloadStopIsKept() {
  const auto db = MakeTempDbPath("model-download-stop");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "store01";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, host.node_name,
                                 keys.private_key_base64, "download fixture");
  naim::ModelLibraryDownloadJobRecord job;
  job.id = "stop-download";
  job.node_name = host.node_name;
  job.status = "running";
  store.UpsertModelLibraryDownloadJob(job);
  naim::HostAssignment assignment;
  assignment.node_name = host.node_name;
  assignment.assignment_type = "model-library-download";
  assignment.plane_name = "model-library:" + job.id;
  assignment.max_attempts = 3;
  assignment.desired_state_json = json{{"job_id", job.id}}.dump();
  store.EnqueueHostAssignments({assignment});
  const auto claimed = store.ClaimNextHostAssignment(host.node_name);
  Expect(claimed.has_value(), "download fixture was not claimed");
  std::uint64_t sequence = 0;
  const auto send = [&](const std::string &action, const json &body) {
    const auto message =
        "assignments/" + std::to_string(claimed->id) + "/" + action;
    return DecryptResponse(
        Send(service, db,
             EncryptedHostRequest("/api/v1/hostd/" + message, host.node_name,
                                  token, message, ++sequence, body)),
        host.node_name, token, message);
  };
  const auto poll = [&] {
    return send("progress", json{{"control_poll", true}}).at("continue");
  };
  Expect(poll() == true, "a running download was stopped without a request");
  job.status = "stopping";
  store.UpsertModelLibraryDownloadJob(job);
  send("progress", json{{"phase", "acquiring-model"}, {"bytes_done", 100}});
  const auto reported = store.LoadModelLibraryDownloadJob(job.id);
  Expect(reported && reported->status == "stopping" && reported->bytes_done == 100,
         "a progress report replaced the stop request");
  Expect(poll() == false, "hostd was not told to stop the download");
  send("failed", json{{"status_message", "stopped by operator"}, {"retry", false}});
  const auto stopped = store.LoadModelLibraryDownloadJob(job.id);
  Expect(stopped && stopped->status == "stopped" && stopped->phase == "stopped" &&
             stopped->error_message.empty(),
         "a stopped download was recorded as a failure");
  Expect(store.LoadHostAssignment(claimed->id)->status ==
             naim::HostAssignmentStatus::Failed,
         "the stopped download assignment stayed open");
  std::cout << "ok: model-download-stop-is-kept\n";
}

// The node gets a deletion only after the last check, and the deletion job has
// the result. A completed deletion is not a source of model files.
void TestModelDeletionJob() {
  const auto db = MakeTempDbPath("model-deletion-job");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "store01";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, host.node_name,
                                 keys.private_key_base64, "deletion fixture");
  std::uint64_t sequence = 0;
  const auto send = [&](const std::string& message, const json& body) {
    return DecryptResponse(
        Send(service, db,
             EncryptedHostRequest("/api/v1/hostd/" + message, host.node_name,
                                  token, message, ++sequence, body)),
        host.node_name, token, message);
  };
  const auto next = [&] {
    return send("assignments/next", {{"node_name", host.node_name},
                                     {"preferred_control_transport", "http-long-poll"},
                                     {"wait_ms", 1}})
        .at("assignment");
  };
  const std::string path = "/naim-deletion-test/model.gguf";
  const auto queue = [&](const std::string& id) {
    naim::ModelLibraryDownloadJobRecord job;
    job.id = id;
    job.job_kind = "deletion";
    job.status = "queued";
    job.node_name = host.node_name;
    job.target_paths = {path};
    store.UpsertModelLibraryDownloadJob(job);
    naim::HostAssignment assignment;
    assignment.node_name = host.node_name;
    assignment.assignment_type = "model-library-delete";
    assignment.plane_name = "model-library-delete:" + id;
    assignment.max_attempts = 1;
    assignment.desired_state_json = json{{"item_path", path},
                                         {"paths", {path}},
                                         {"job_ids", json::array()},
                                         {"deletion_job_id", id}}
                                        .dump();
    store.EnqueueHostAssignments({assignment});
  };
  const auto status = [&](const std::string& id) {
    return store.LoadModelLibraryDownloadJob(id)->status;
  };

  queue("accepted");
  const auto assignment = next();
  Expect(!assignment.is_null() && status("accepted") == "running",
         "the node did not get the deletion");
  const auto action = "assignments/" + std::to_string(assignment.at("id").get<int>()) + "/";
  send(action + "failed", {{"status_message", "disk error"}, {"retry", false}});
  Expect(status("accepted") == "failed", "the job does not show the failure of the node");
  const auto receipt = send(
      action + "progress", {{"model_library_delete", {{"deleted", {path}}, {"missing", {}}}}});
  Expect(receipt.at("updated") == false, "the fixture assignment is still open");
  Expect(status("accepted") == "completed", "the late result of the node was lost");

  queue("in-use");
  naim::DesiredState plane;
  plane.plane_name = "user-plane";
  plane.plane_mode = naim::PlaneMode::Llm;
  naim::BootstrapModelSpec model;
  model.model_id = "fixture";
  model.served_model_name = "fixture";
  model.local_path = path;
  plane.bootstrap_model = model;
  plane.inference.runtime_engine = "llama.cpp";
  naim::NodeInventory node;
  node.name = "worker-a";
  plane.nodes.push_back(node);
  naim::InstanceSpec infer;
  infer.name = "infer-user-plane";
  infer.role = naim::InstanceRole::Infer;
  infer.plane_name = plane.plane_name;
  infer.node_name = node.name;
  plane.instances.push_back(infer);
  store.ReplaceDesiredState(plane, 1);
  Expect(next().is_null() && status("in-use") == "failed" &&
             store.LoadModelLibraryDownloadJob("in-use")->error_message.contains("user-plane"),
         "the node got the deletion of a model that a plane uses");
}

// Only the end of the current assignment gives the status of a vault.
void TestVaultApplyResult() {
  const auto db = MakeTempDbPath("vault-apply-result");
  const auto keys = naim::GenerateSigningKeypair();
  naim::ControllerStore store(db);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "store01";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.public_key_base64 = keys.public_key_base64;
  store.UpsertRegisteredHost(host);
  const naim::controller::KnowledgeVaultServiceRepository repository;
  naim::controller::KnowledgeVaultServiceRecord vault;
  vault.service_id = "kv_default";
  vault.node_name = host.node_name;
  vault.status = "starting";
  repository.UpsertService(db, vault);
  naim::controller::TelemetryLiveStore telemetry;
  HostdHttpService service{
      HostdHttpSupport(TestEventSink(), naim::test::kDefaultSettings.control, telemetry)};
  const auto token = OpenSession(service, db, host.node_name, keys.private_key_base64, "vault");
  std::uint64_t sequence = 0;
  const auto claim = [&] {
    const auto claimed = store.ClaimNextHostAssignment(host.node_name);
    Expect(claimed.has_value(), "the node did not get the work for the vault");
    return claimed->id;
  };
  const auto queue = [&] {
    naim::HostAssignment assignment;
    assignment.node_name = host.node_name;
    assignment.assignment_type = "knowledge-vault-apply";
    assignment.plane_name = "knowledge-vault:kv_default";
    assignment.max_attempts = 3;
    assignment.desired_state_json = json{{"service_id", "kv_default"}}.dump();
    store.EnqueueHostAssignments({assignment}, "superseded");
  };
  const auto status_after = [&](int id, const std::string& action, const json& body) {
    const auto message = "assignments/" + std::to_string(id) + "/" + action;
    DecryptResponse(Send(service, db,
                         EncryptedHostRequest("/api/v1/hostd/" + message, host.node_name, token,
                                              message, ++sequence, body)),
                    host.node_name, token, message);
    return repository.LoadService(db, "kv_default")->status;
  };

  queue();
  const auto first = claim();
  Expect(status_after(first, "failed", {{"status_message", "busy"}, {"retry", true}}) == "starting",
         "a new try must keep the status");
  Expect(claim() == first, "the node must try the same work again");
  queue();
  Expect(status_after(first, "applied", json::object()) == "starting",
         "a replaced assignment must not give the status");
  const auto second = claim();
  Expect(status_after(second, "failed", {{"status_message", "no image"}, {"retry", false}}) ==
             "unavailable",
         "the failure must be visible");
  queue();
  Expect(status_after(claim(), "applied", json::object()) == "ready", "the vault must be ready");
}

}  // namespace

int hostd_http_service_tests() {
  naim::InitializeCrypto();
  TestIndependentWorkerClientSessions();
  TestControlNodeGivesFingerprintOfItsKey();
  TestDamagedKeyOfControlNodeStopsNoNode();
  TestObservationUpdatesStoredStorageRoot();
  TestObservationAppliesDeclaredRoles();
  TestObservationPersistsTrainingProtocols();
  TestTrainingUploadRequiresBoundEncryptedSession();
  TestEmptyFileUploadTicket();
  TestTrainingPublicationRetryKeepsHttpProgress();
  TestModelDownloadStopIsKept();
  TestModelDeletionJob();
  TestVaultApplyResult();
  TestExpiredTicketsAreRemoved();
  TestStorageRelativeTransferTicket();
  TestImageTransferTicket();
  TestTrainingBudgetRequiresClaimedBoundEncryptedSession();
  TestLongPollResponseUsesOriginalSessionToken();
  std::cout << "ok: long-poll-response-uses-original-session-token\n";
  return 0;

}
