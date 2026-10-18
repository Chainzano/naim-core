#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "host/hostd_http_service.h"
#include "host/hostd_http_support.h"
#include "training/training_uploads.h"
#include "naim/security/crypto_utils.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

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
  const auto response = service.HandleRequest(db_path, request);
  Expect(response.has_value(), "hostd service should handle request " + request.path);
  return *response;
}

std::string OpenSession(
  const HostdHttpService& service,
  const std::string& db_path,
  const std::string& node_name,
  const std::string& private_key_base64,
  const std::string& status_message,
  const bool force_rekey = false,
  const bool supports_session_resume = true) {
  const std::string nonce = naim::RandomTokenBase64(24);
  const std::string timestamp =
    std::to_string(std::chrono::system_clock::to_time_t(
      std::chrono::system_clock::now()));
  const std::string signed_message =
    "hostd-session-open\n" + node_name + "\n" + timestamp + "\n" + nonce;
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/hostd/session/open";
  request.body =
    json{
         {"node_name", node_name},
         {"timestamp", timestamp},
         {"nonce", nonce},
         {"signature", naim::SignDetachedBase64(signed_message, private_key_base64)},
         {"force_rekey", force_rekey},
         {"supports_session_resume", supports_session_resume},
         {"status_message", status_message},
         }.dump();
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
  const std::string signed_message =
    "hostd-session-open\n" + node_name + "\n" + timestamp + "\n" + nonce;
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/hostd/session/open";
  request.body = json{
                   {"node_name", node_name},
                   {"timestamp", timestamp},
                   {"nonce", nonce},
                   {"signature", naim::SignDetachedBase64(signed_message, private_key_base64)},
                 }.dump();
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
  Expect(response.status_code == 200, "encrypted response should be HTTP 200");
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

  HostdHttpService service{HostdHttpSupport(TestEventSink())};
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
  Expect(host->session_token == second_token,
         "late long-poll response must not restore the old session token");

  const std::string legacy_token = OpenSession(
    service, db_path, node_name, keypair.private_key_base64, "legacy", false, false);
  const std::string next_legacy_token = OpenSession(
    service, db_path, node_name, keypair.private_key_base64, "legacy-next", false, false);
  Expect(
    next_legacy_token != legacy_token,
    "legacy hosts without session-resume capability must receive a fresh sequence space");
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
  HostdHttpService service{HostdHttpSupport(TestEventSink())};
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
  Expect(store.LoadRegisteredHost(node)->session_host_sequence == 2,
         "a rejected replay must not change the accepted sequence");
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
  HostdHttpService service{HostdHttpSupport(TestEventSink())};
  const auto token =
      OpenSession(service, db_path, node, keys.private_key_base64, "test");
  std::uint64_t sequence = 0;
  const auto send = [&](const json &runtime) {
    return Send(service, db_path,
                EncryptedHostRequest("/api/v1/hostd/observations", node, token,
                                     "observations/upsert", ++sequence,
                                     json{{"node_name", node},
                                          {"status", "idle"},
                                          {"runtime_capabilities", runtime}}));
  };
  const json supported = {{"training_executor", 1},
                          {"reader_checkpoint_comparison", 1},
                          {"training_credentials", 1},
                          {"training_storage_browser", 1}, {"training_upload", 1}};
  auto advertised = supported;
  advertised["unknown_protocol"] = 1;
  (void)DecryptResponse(send(advertised), node, token, "observations/upsert");
  const auto stored = [&]() {
    return json::parse(store.LoadRegisteredHost(node)->capabilities_json)
        .at("runtime_capabilities");
  };
  Expect(stored() == supported, "all supported Training protocols must reach "
                                "scheduling and source browsing");
  for (const auto *key : {"training_executor", "reader_checkpoint_comparison",
                          "training_credentials", "training_storage_browser", "training_upload"}) {
    for (const auto &invalid : json::array({-1, 2, 0.5, true, "1", nullptr})) {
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
  HostdHttpService service{HostdHttpSupport(TestEventSink())};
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

}  // namespace

int hostd_http_service_tests() {
  naim::InitializeCrypto();
  TestObservationUpdatesStoredStorageRoot();
  TestObservationPersistsTrainingProtocols();
  TestTrainingUploadRequiresBoundEncryptedSession();
  TestLongPollResponseUsesOriginalSessionToken();
  std::cout << "ok: long-poll-response-uses-original-session-token\n";
  return 0;

}
