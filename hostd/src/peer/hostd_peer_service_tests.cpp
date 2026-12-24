#include "naim/host/peer/batch_encoding.h"
#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_peer_image_support.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/host/peer/hostd_peer_image_catalog.h"
#include "naim/host/peer/hostd_peer_service.h"
#include "naim/runtime/peer_image_policy.h"
#include "naim/security/crypto_utils.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace std::chrono_literals;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

#if !defined(_WIN32)

class ScopedEnvironment final {
 public:
  ScopedEnvironment(std::string name, const std::string& value)
      : name_(std::move(name)) {
    if (const char* current = std::getenv(name_.c_str()); current != nullptr) {
      previous_ = current;
      had_previous_ = true;
    }
    setenv(name_.c_str(), value.c_str(), 1);
  }

  ~ScopedEnvironment() {
    if (had_previous_) {
      setenv(name_.c_str(), previous_.c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::string previous_;
  bool had_previous_ = false;
};

class TemporaryDirectory final {
 public:
  TemporaryDirectory() {
    path_ = std::filesystem::temp_directory_path() /
            ("naim-hostd-peer-tests-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path_);
  }

  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

int ReservePort(const int socket_type) {
  const int fd = socket(AF_INET, socket_type, 0);
  Expect(fd >= 0, "failed to create port reservation socket");
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  Expect(
      bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
      "failed to reserve a local port");
  socklen_t address_size = sizeof(address);
  Expect(
      getsockname(fd, reinterpret_cast<sockaddr*>(&address), &address_size) == 0,
      "failed to read a reserved local port");
  const int port = ntohs(address.sin_port);
  close(fd);
  return port;
}

int Connect(const int port, const char* host = "127.0.0.1") {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = 2;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  inet_pton(AF_INET, host, &address.sin_addr);
  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  const int connected =
      connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  pollfd ready{fd, POLLOUT, 0};
  int error = 0;
  socklen_t error_size = sizeof(error);
  if ((connected != 0 && errno != EINPROGRESS) ||
      (connected != 0 && poll(&ready, 1, 500) <= 0) ||
      getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_size) != 0 ||
      error != 0) {
    close(fd);
    return -1;
  }
  fcntl(fd, F_SETFL, flags);
  return fd;
}

void SendText(const int fd, const std::string& value) {
  std::size_t sent = 0;
  while (sent < value.size()) {
    const ssize_t count = send(fd, value.data() + sent, value.size() - sent, 0);
    Expect(count > 0, "failed to send peer test request");
    sent += static_cast<std::size_t>(count);
  }
}

std::string ReadResponse(const int fd) {
  std::string response;
  char buffer[4096];
  while (true) {
    const ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
    if (count <= 0) {
      break;
    }
    response.append(buffer, static_cast<std::size_t>(count));
  }
  return response;
}

void WaitForListener(const int port) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    const int fd = Connect(port);
    if (fd >= 0) {
      SendText(fd, "GET /peer/v1/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
      const std::string response = ReadResponse(fd);
      close(fd);
      if (response.find(" 200 ") != std::string::npos) {
        return;
      }
    }
    std::this_thread::sleep_for(20ms);
  }
  throw std::runtime_error("peer test listener did not become ready");
}

nlohmann::json ReadStateFile(const std::filesystem::path& path) {
  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("peer discovery state is not readable: " + path.string());
  }
  std::string value(
      (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  if (value.empty()) {
    throw std::runtime_error("peer discovery state is empty: " + path.string());
  }
  const auto parsed = nlohmann::json::parse(value, nullptr, false);
  if (parsed.is_discarded()) {
    throw std::runtime_error(
        "peer discovery state is invalid JSON: " + path.string());
  }
  return parsed;
}

void TestPeerResourceBounds() {
  TemporaryDirectory temporary;
  const int peer_port = ReservePort(SOCK_STREAM);
  const int discovery_port = ReservePort(SOCK_DGRAM);
  ScopedEnvironment peer_port_env("NAIM_HOSTD_PEER_PORT", std::to_string(peer_port));
  ScopedEnvironment discovery_port_env(
      "NAIM_HOSTD_DISCOVERY_PORT", std::to_string(discovery_port));
  ScopedEnvironment group_env("NAIM_HOSTD_DISCOVERY_GROUP", "239.255.42.61");
  ScopedEnvironment bind_env("NAIM_HOSTD_PEER_BIND_ADDRESS", "127.0.0.1");
  ScopedEnvironment advertise_env("NAIM_HOSTD_PEER_ADVERTISE_ADDRESS",
                                  "127.0.0.1");
  ScopedEnvironment mode_env("NAIM_HOSTD_DISCOVERY_MODE", "udp-unicast");
  ScopedEnvironment peers_env("NAIM_HOSTD_DISCOVERY_PEERS", "127.0.0.1");
  ScopedEnvironment connection_env("NAIM_HOSTD_PEER_MAX_CONNECTIONS", "2");
  ScopedEnvironment peer_limit_env("NAIM_HOSTD_PEER_MAX_DISCOVERED_NODES", "3");
  ScopedEnvironment peer_ttl_env("NAIM_HOSTD_PEER_IDLE_TTL_SECONDS", "1");
  ScopedEnvironment ticket_limit_env("NAIM_HOSTD_PEER_MAX_TRANSFER_TICKETS", "2");

  naim::hostd::NaimNodeConfig options;
  options.controller_url = "http://127.0.0.1:1";
  options.node_name = "peer-test-local";
  options.state_root = temporary.path() / "state";
  options.storage_root = (temporary.path() / "storage").string();
  std::filesystem::create_directories(options.storage_root);

  naim::hostd::HostdPeerService service(std::move(options));
  service.Start();
  WaitForListener(peer_port);
  std::this_thread::sleep_for(250ms);

  const int wrong_interface = Connect(peer_port, "127.0.0.2");
  if (wrong_interface >= 0) close(wrong_interface);
  Expect(wrong_interface < 0,
         "peer HTTP must bind only the configured address");
  const int udp = socket(AF_INET, SOCK_DGRAM, 0);
  Expect(udp >= 0, "cannot open UDP test socket");
  sockaddr_in destination{};
  destination.sin_family = AF_INET;
  destination.sin_port = htons(static_cast<uint16_t>(discovery_port));
  inet_pton(AF_INET, "127.0.0.1", &destination.sin_addr);
  for (const std::string malformed :
       {"[]", "null", "{\"service\":1}",
        "{\"service\":\"naim-peer-v1\",\"node_name\":false}"}) {
    sendto(udp, malformed.data(), malformed.size(), 0,
           reinterpret_cast<sockaddr*>(&destination), sizeof(destination));
  }
  close(udp);
  std::this_thread::sleep_for(100ms);
  const int healthy = Connect(peer_port);
  Expect(healthy >= 0,
         "peer service must survive malformed UDP discovery fields");
  SendText(healthy, "GET /peer/v1/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  const auto health = ReadResponse(healthy);
  close(healthy);
  Expect(health.find(" 200 ") != std::string::npos,
         "peer health must remain available");
  const auto health_body = nlohmann::json::parse(health.substr(health.find("\r\n\r\n") + 4));
  Expect(health_body.at("network_config_version") == 1 &&
             health_body.at("bind_address") == "127.0.0.1" &&
             health_body.at("discovery_mode") == "udp-unicast" &&
             health_body.at("peer_endpoint") == "http://127.0.0.1:" + std::to_string(peer_port),
         "health must report the applied network contract");

  std::vector<int> held_connections;
  for (int index = 0; index < 2; ++index) {
    const int fd = Connect(peer_port);
    Expect(fd >= 0, "failed to open held peer connection");
    SendText(fd, "GET /peer/v1/health HTTP/1.1\r\nHost: localhost\r\n");
    held_connections.push_back(fd);
  }
  std::this_thread::sleep_for(100ms);
  const int excess = Connect(peer_port);
  Expect(excess >= 0, "failed to open excess peer connection");
  SendText(excess, "GET /peer/v1/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  const std::string excess_response = ReadResponse(excess);
  close(excess);
  Expect(
      excess_response.find(" 503 ") != std::string::npos,
      "peer service must reject connections above its active limit");
  for (const int fd : held_connections) {
    close(fd);
  }
  std::this_thread::sleep_for(100ms);

  const int oversized = Connect(peer_port);
  Expect(oversized >= 0, "failed to open oversized peer request connection");
  SendText(
      oversized,
      "POST /peer/v1/files/upload-chunk HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Length: 67108865\r\n\r\n");
  const std::string oversized_response = ReadResponse(oversized);
  close(oversized);
  Expect(
      oversized_response.find(" 413 ") != std::string::npos,
      "peer service must reject a body above the model-transfer chunk limit");

  for (int index = 0; index < 5; ++index) {
    service.RecordPeerForTesting("peer-test-" + std::to_string(index));
  }
  service.FlushPeerStateForTesting();
  const auto state_path = temporary.path() / "state" / "peer-discovery.json";
  {
    const auto state = ReadStateFile(state_path);
    Expect(
        state.at("peers").size() == 3,
        "peer discovery state must remain within its configured capacity");
  }

  std::this_thread::sleep_for(1500ms);
  service.FlushPeerStateForTesting();
  {
    const auto state = ReadStateFile(state_path);
    Expect(
        state.at("peers").empty(),
        "peer discovery state must evict entries after the idle TTL");
  }
  service.Stop();
}

void TestPeerConfiguration() {
  for (const auto& setting : std::vector<std::pair<std::string, std::string>>{
           {"NAIM_HOSTD_PEER_BIND_ADDRESS", "not-an-address"},
           {"NAIM_HOSTD_PEER_ADVERTISE_ADDRESS", "0.0.0.0"},
           {"NAIM_HOSTD_DISCOVERY_MODE", "unknown"},
           {"NAIM_HOSTD_DISCOVERY_PEERS", "127.0.0.1,invalid"}}) {
    ScopedEnvironment value(setting.first, setting.second);
    bool rejected = false;
    try {
      naim::hostd::HostdPeerService service({});
    } catch (const std::exception&) {
      rejected = true;
    }
    Expect(rejected,
           "invalid peer configuration must fail before opening sockets");
  }
}

void TestShutdownAfterStateWriteFailure() {
  TemporaryDirectory temporary;
  ScopedEnvironment discovery_port("NAIM_HOSTD_DISCOVERY_PORT",
                                  std::to_string(ReservePort(SOCK_DGRAM)));
  naim::hostd::NaimNodeConfig options;
  options.state_root = temporary.path() / "blocked-state";
  std::ofstream(options.state_root) << "a file cannot contain peer state";
  {
    naim::hostd::HostdPeerService service(options);
    bool rejected = false;
    try {
      service.RecordPeerForTesting("fixture-peer");
    } catch (const std::exception&) {
      rejected = true;
    }
    Expect(rejected, "state publication failure must be reported to its caller");
    // The dirty state fails again during destruction. Cleanup must not terminate.
  }
}

constexpr int kBenchmarkChunkBytes = 4 * 1024 * 1024;
constexpr int kBenchmarkChunkCount = 16;
constexpr int kBenchmarkFileBytes = kBenchmarkChunkCount * kBenchmarkChunkBytes;

struct FileDecisions {
  std::atomic<int> reads{0}, writes{0};
  std::atomic<bool> revoked{false};
  std::array<std::string, 2> benchmark_digests;
  std::atomic<int> read_seconds{0};
  std::string root;
};

std::unique_ptr<naim::hostd::HostdBackend> FileBackend(FileDecisions& decisions);

void TestScopedFileTransfers() {
  TemporaryDirectory temporary;
  const int port = ReservePort(SOCK_STREAM);
  ScopedEnvironment peer_port("NAIM_HOSTD_PEER_PORT", std::to_string(port));
  ScopedEnvironment discovery_port("NAIM_HOSTD_DISCOVERY_PORT",
                                   std::to_string(ReservePort(SOCK_DGRAM)));
  ScopedEnvironment bind("NAIM_HOSTD_PEER_BIND_ADDRESS", "127.0.0.1");
  ScopedEnvironment advertise("NAIM_HOSTD_PEER_ADVERTISE_ADDRESS", "127.0.0.1");
  ScopedEnvironment discovery("NAIM_HOSTD_DISCOVERY_MODE", "udp-unicast");
  ScopedEnvironment peers("NAIM_HOSTD_DISCOVERY_PEERS", "127.0.0.1");
  naim::hostd::NaimNodeConfig options;
  options.controller_url = "http://127.0.0.1:1";
  options.node_name = "file-publication-fixture";
  options.state_root = temporary.path() / "state";
  options.storage_root = (temporary.path() / "storage").string();
  std::filesystem::create_directories(options.storage_root);
  FileDecisions decisions;
  decisions.root = options.storage_root;
  if (std::getenv("NAIM_TEST_TRANSFER_BENCHMARK")) {
    decisions.benchmark_digests[0] =
        naim::ComputeSha256Hex(std::string(kBenchmarkFileBytes, 'a'));
    decisions.benchmark_digests[1] =
        naim::ComputeSha256Hex(std::string(kBenchmarkFileBytes, 'b'));
  }
  naim::hostd::HostdPeerService service(options);
  service.SetBackendForTesting(FileBackend(decisions));
  service.Start();
  WaitForListener(port);
  const auto exchange = [&](const std::string &path, const std::string &body,
                            const std::string &headers = "") {
    const int socket = Connect(port);
    Expect(socket >= 0, "file publication fixture could not connect");
    SendText(socket, "POST /peer/v1/files/" + path +
                         " HTTP/1.1\r\nHost: localhost\r\n" + headers +
                         "Content-Length: " + std::to_string(body.size()) +
                         "\r\n\r\n" + body);
    const auto response = ReadResponse(socket);
    close(socket);
    return response;
  };
  const auto control = [&](const std::string &action,
                           const std::string &ticket) {
    return exchange(action, nlohmann::json{{"ticket_id", ticket}}.dump(),
                    "Content-Type: application/json\r\n");
  };
  service.AuthorizeUploadForTesting("empty", "dataset/empty.jsonl",
                                    naim::ComputeSha256Hex(""), 0);
  Expect(control("upload-start", "empty").find(" 200 ") != std::string::npos,
         "an empty dataset file could not start publication");
  Expect(control("upload-complete", "empty").find("completed") !=
                 std::string::npos &&
             std::filesystem::file_size(
                 std::filesystem::path(options.storage_root) /
                 "dataset/empty.jsonl") == 0,
         "a zero-byte file did not pass final size and checksum validation");
  const auto digest = naim::ComputeSha256Hex("data");
  service.AuthorizeUploadForTesting("first", "model/shared.bin", digest, 4);
  service.AuthorizeUploadForTesting("second", "model/shared.bin", digest, 4);
  Expect(control("upload-start", "first").find(" 200 ") != std::string::npos &&
             control("upload-start", "second").find(" 200 ") !=
                 std::string::npos,
         "two tickets could not prepare the same immutable file");
  for (const auto *ticket : {"first", "second"})
    Expect(exchange(
               "upload-chunk", "data",
               "Content-Type: application/octet-stream\r\nX-Naim-Ticket-Id: " +
                   std::string(ticket) + "\r\nX-Naim-Offset: 0\r\n")
                   .find(" 200 ") != std::string::npos,
           "one upload ticket truncated another ticket's partial file");
  Expect(control("upload-complete", "first").find("completed") !=
                 std::string::npos &&
             control("upload-complete", "second").find("already_exists") !=
                 std::string::npos,
         "concurrent equal publications did not retain one checked file");
  // A grant can cover a payload directory and its manifest. A per-file
  // download must return only the requested path, including on cached grants.
  const auto storage = std::filesystem::path(options.storage_root);
  const auto manifest_path = storage / "checked-manifest.json";
  std::ofstream(manifest_path) << "{}";
  service.AuthorizeDownloadForTesting(
      "scoped", {(storage / "model").string(), manifest_path.string()});
  for (const auto &selected : {manifest_path, storage / "model/shared.bin"}) {
    const auto response = exchange(
        "manifest", nlohmann::json{{"ticket_id", "scoped"},
                                  {"source_paths", {selected.string()}}}.dump());
    Expect(response.find(" 200 ") != std::string::npos,
           "an authorized file could not produce its manifest");
    const auto body = nlohmann::json::parse(
        response.substr(response.find("\r\n\r\n") + 4));
    Expect(body.at("roots").size() == 1 &&
               body.at("roots")[0].at("source_path") == selected.string() &&
               body.at("roots")[0].at("kind") == "file" &&
               body.at("files").size() == 1 &&
               body.at("files")[0].at("source_path") == selected.string(),
           "a file request expanded to all paths allowed by its grant");
  }
  Expect(exchange("manifest", nlohmann::json{
             {"ticket_id", "scoped"},
             {"source_paths", {(storage / "dataset/empty.jsonl").string()}}}.dump())
                 .find(" 403 ") != std::string::npos,
         "a file outside the selected grant entered a manifest");
  // A selected exact file must not resolve unrelated paths in the same grant.
  const auto unused = storage / "unused-loop";
  std::filesystem::create_symlink(unused, unused);
  service.AuthorizeDownloadForTesting(
      "exact", {unused.string(), manifest_path.string()});
  Expect(exchange("manifest", nlohmann::json{
             {"ticket_id", "exact"},
             {"source_paths", {manifest_path.string()}}}.dump())
                 .find(" 200 ") != std::string::npos,
         "an unused broken path blocked an authorized exact file");
  const auto outside = temporary.path() / "outside.bin";
  std::ofstream(outside) << "private";
  const auto escape = storage / "escape.bin";
  std::filesystem::create_symlink(outside, escape);
  service.AuthorizeDownloadForTesting("escape", {escape.string()});
  Expect(exchange("manifest", nlohmann::json{
             {"ticket_id", "escape"},
             {"source_paths", {escape.string()}}}.dump())
                 .find(" 403 ") != std::string::npos,
         "an exact file grant followed a link outside storage");
  {
    std::ofstream changed(std::filesystem::path(options.storage_root) /
                          "model/shared.bin");
    changed << "bad!";
  }
  Expect(
      control("upload-start", "first").find(" 409 ") != std::string::npos,
      "an existing file with incorrect bytes was treated as a verified copy");
  for (const auto &entry : std::filesystem::directory_iterator(
           std::filesystem::path(options.storage_root) / "model"))
    Expect(entry.path().extension() == ".bin",
           "a completed duplicate upload left a partial file");
  // A batch ticket binds the complete manifest and cannot be used by the
  // single-file endpoint or to write outside its authorized prefix.
  const nlohmann::json batch{
      {"version", 1},
      {"files", nlohmann::json::array(
                    {{{"relative_path", "training/artifacts/v2/" + std::string(64, 'a') + "/payload/empty"},
                      {"sha256", naim::ComputeSha256Hex("")},
                      {"size_bytes", 0}}})}};
  service.AuthorizeUploadForTesting("batch", "training/artifacts",
                                    naim::ComputeSha256Hex(batch.dump()),
                                    batch.dump().size(), "batch-v1");
  Expect(control("upload-start", "batch").find(" 403 ") != std::string::npos,
         "A batch capability was accepted by the single-file endpoint.");
  auto changed = batch;
  changed["files"][0]["relative_path"] = "other/empty";
  Expect(
      exchange(
          "batch-start",
          nlohmann::json{{"ticket_id", "batch"}, {"manifest", changed}}.dump())
              .find(" 403 ") != std::string::npos,
      "A batch ticket authorized a different manifest.");
  changed["files"][0]["relative_path"] = "training/artifacts/other/empty";
  service.AuthorizeUploadForTesting("wrong-layout", "training/artifacts",
                                    naim::ComputeSha256Hex(changed.dump()),
                                    changed.dump().size(), "batch-v1");
  Expect(exchange("batch-start", nlohmann::json{{"ticket_id", "wrong-layout"},
                                               {"manifest", changed}}.dump())
             .find(" 403 ") != std::string::npos,
         "A matching digest authorized a path outside the publication layout.");
  const auto start = exchange(
      "batch-start",
      nlohmann::json{{"ticket_id", "batch"}, {"manifest", batch}}.dump());
  Expect(start.find(" 200 ") != std::string::npos &&
             start.find("ready") != std::string::npos,
         "The peer did not accept an exact authorized batch manifest.");
  Expect(start.find("chunk_encoding") != std::string::npos &&
             start.find("zstd") != std::string::npos,
         "The peer did not advertise chunk compression.");
  const std::string plain(128 * 1024, 'x');
  const auto encoded = naim::hostd::CompressBatchChunk(plain);
  Expect(encoded && naim::hostd::ExpandBatchChunk(*encoded) == plain &&
             !naim::hostd::CompressBatchChunk("tiny"),
         "The chunk codec changed bytes or expanded a small fragment.");
  const std::string metadata =
      "X-Naim-Ticket-Id: batch\r\nX-Naim-Offset: 0\r\nX-Naim-Chunk-Encoding: ";
  Expect(exchange("batch-chunk", *encoded, metadata + "unknown\r\n")
                 .find(" 409 ") != std::string::npos &&
             exchange("batch-chunk", *encoded + *encoded, metadata + "zstd\r\n")
                 .find(" 409 ") != std::string::npos &&
             exchange("batch-chunk", encoded->substr(1), metadata + "zstd\r\n")
                 .find(" 409 ") != std::string::npos,
         "Invalid batch encoding changed the receiver offset.");
  const auto accepted = exchange("batch-chunk", *encoded, metadata + "zstd\r\n");
  Expect(accepted.find(" 200 ") != std::string::npos &&
             accepted.find("131072") != std::string::npos &&
             exchange("batch-chunk", plain,
                      "X-Naim-Ticket-Id: batch\r\nX-Naim-Offset: 0\r\n")
                 .find(" 200 ") != std::string::npos,
         "A raw retry did not reuse the decompressed byte offset.");
  Expect(
      exchange("batch-download",
               nlohmann::json{
                   {"ticket_id", "scoped"},
                   {"files", nlohmann::json::array(
                                 {{{"source_path",
                                    (storage / "dataset/empty.jsonl").string()},
                                   {"sha256", naim::ComputeSha256Hex("")},
                                   {"size_bytes", 0}}})}}
                   .dump())
              .find(" 403 ") != std::string::npos,
      "A download batch escaped its selected artifact grant.");
  // Zero cache time forces the batch handler to reuse just this request's decision.
  const auto many = storage / "many";
  std::filesystem::create_directories(many);
  auto files = nlohmann::json::array();
  for (int i = 0; i < 256; ++i) {
    const auto path = many / std::to_string(i);
    std::ofstream(path) << "data";
    files.push_back({{"source_path", path.string()}, {"sha256", digest}, {"size_bytes", 4}});
  }
  const auto download = [&] {
    return exchange("batch-download",
                    nlohmann::json{{"ticket_id", "many"}, {"files", files}}.dump());
  };
  Expect(download().find(" 200 ") != std::string::npos && decisions.reads == 1,
         "256 files must use one controller decision");
  files.back()["source_path"] = manifest_path.string();
  Expect(download().find(" 403 ") != std::string::npos && decisions.reads == 2,
         "the last file must stay inside the approved batch");
  Expect(exchange("manifest", nlohmann::json{
             {"ticket_id", "many"}, {"source_paths", {(many / "0").string(),
                                                       (many / "1").string()}}}.dump())
             .find(" 200 ") != std::string::npos && decisions.reads == 3,
         "a multi-root manifest must use one controller decision");

  if (!decisions.benchmark_digests[0].empty()) {
    const std::array chunks{std::string(kBenchmarkChunkBytes, 'a'),
                            std::string(kBenchmarkChunkBytes, 'b')};
    const auto upload = [&](const std::string& ticket, int stream) {
      Expect(control("upload-start", ticket).find(" 200 ") != std::string::npos,
             "benchmark start failed for " + ticket);
      for (int i = 0; i < kBenchmarkChunkCount; ++i) {
        Expect(exchange("upload-chunk", chunks[stream],
                        "X-Naim-Ticket-Id: " + ticket + "\r\nX-Naim-Offset: " +
                            std::to_string(i * kBenchmarkChunkBytes) + "\r\n")
                   .find(" 200 ") != std::string::npos,
               "benchmark write failed for " + ticket);
      }
      Expect(control("upload-complete", ticket).find("completed") != std::string::npos,
             "benchmark commit failed for " + ticket);
    };
    const auto verify = [&](const std::string& ticket, int stream) {
      const auto path = storage / "training" / ticket;
      Expect(std::filesystem::file_size(path) == kBenchmarkFileBytes &&
                 naim::ComputeFileSha256Hex(path.string()) ==
                     decisions.benchmark_digests[stream],
             "benchmark published incorrect bytes for " + ticket);
      std::filesystem::remove(path);
    };

    // Measure both modes with identical payloads through one HTTP listener.
    int round = 0;
    for (const int streams : {1, 2}) {
      for (const auto* mode : {"fresh", "reuse", "reuse", "fresh", "fresh", "reuse"}) {
        const auto prefix = std::string("bench-") + mode + "-" +
                            std::to_string(round++);
        const auto first = prefix + "-0";
        const auto second = prefix + "-1";
        const auto before = decisions.writes.load();
        const auto started = std::chrono::steady_clock::now();
        if (streams == 2) {
          auto other_upload = std::async(std::launch::async, upload, second, 1);
          upload(first, 0);
          other_upload.get();
        } else {
          upload(first, 0);
        }
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const auto validations = decisions.writes.load() - before;
        verify(first, 0);
        if (streams == 2) verify(second, 1);
        std::cout << (streams == 2 ? "parallel transfer " : "transfer ")
                  << mode << " MiB=" << streams * 64 << " validations=" << validations
                  << " ms="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                  << std::endl;
      }
    }
    decisions.writes = 0;
  }
  Expect(control("upload-start", "live").find(" 200 ") != std::string::npos,
         "start live publication");
  for (int offset = 0; offset < 16; ++offset)
    Expect(exchange("upload-chunk", "a", "X-Naim-Ticket-Id: live\r\nX-Naim-Offset: " +
                    std::to_string(offset) + "\r\n").find(" 200 ") != std::string::npos,
           "write authorized chunk");
  Expect(decisions.writes == 1, "consecutive chunks must share the short approval");
  decisions.read_seconds = 1;
  files.erase(files.end() - 1);
  Expect(download().find(" 200 ") != std::string::npos && decisions.reads == 4,
         "start bounded read");
  decisions.revoked = true;
  Expect(control("upload-complete", "live").find(" 403 ") != std::string::npos &&
             decisions.writes == 2 && !std::filesystem::exists(storage / "training/checked.bin"),
         "publication must recheck the claim even within the cache interval");
  std::this_thread::sleep_for(1050ms);
  Expect(download().find(" 403 ") != std::string::npos && decisions.reads == 5,
         "a revoked read cannot outlive the controller cache interval");
  service.Stop();
}


// Each fake Docker instance has its own image state. Save and load use a tar
// with one config and one layer. The inspection format comes from that layer.
constexpr const char* kFakeDocker = R"SH(#!/bin/bash
state="${NAIM_FAKE_DOCKER_STATE:?}"
key() { printf '%s' "$1" | tr '/:' '__'; }
case "$1" in
  version) exit 0 ;;
  save) dir=$(mktemp -d)
        trap 'rm -rf "$dir"' EXIT
        mkdir "$dir/layer"
        printf 'layer of %s' "$2" >"$dir/layer/layer.tar"
        digest=$(sha256sum "$dir/layer/layer.tar" | cut -d' ' -f1)
        config_file="$state/config-$(key "$2")"
        if [ -f "$config_file" ]; then config=$(cat "$config_file"); else config='{}'; fi
        printf '{"os":"linux","architecture":"amd64","rootfs":{"type":"layers","diff_ids":["sha256:%s"]},"config":%s}' \
          "$digest" "$config" >"$dir/config.json"
        tags="\"$2\""; extra="$state/extra-$(key "$2")"
        [ -f "$extra" ] && tags="$tags,\"$(cat "$extra")\""
        printf '[{"Config":"config.json","RepoTags":[%s],"Layers":["layer/layer.tar"]}]' \
          "$tags" >"$dir/manifest.json"
        if [ -f "$state/changed-layer" ]; then
          printf 'changed layer bytes' >>"$dir/layer/layer.tar"
        fi
        tar -C "$dir" -cf - config.json layer/layer.tar manifest.json; exit $? ;;
  load) printf "load\n" >>"$state/load-attempts"
        dir=$(mktemp -d)
        trap 'rm -rf "$dir"' EXIT
        tar -C "$dir" -xf - 2>/dev/null || exit 1
        digest=$(sha256sum "$dir/layer/layer.tar" | cut -d' ' -f1)
        config=$(sed 's/^.*"config":\(.*\)}$/\1/' "$dir/config.json")
        for tag in $(grep -o '[^"]*/naim/[^"]*' "$dir/manifest.json"); do
          printf 'linux/amd64 ["sha256:%s"]\n' "$digest" >"$state/id-$(key "$tag")"
          printf '%s\n' "$config" >"$state/config-$(key "$tag")"
        done
        exit 0 ;;
  pull) [ -f "$state/registry" ] || exit 1
        name=$(key "$2")
        if [ -f "$state/registry-config" ]; then
          cp "$state/registry-config" "$state/config-$name" || exit 1
        fi
        cat "$state/registry" >"$state/id-$name"; exit $? ;;
esac
if [ "$1 $2" = "image ls" ]; then cat "$state/images" 2>/dev/null; exit 0; fi
if [ "$1 $2" = "image rm" ]; then rm -f "$state/id-$(key "${@: -1}")"; exit 0; fi
if [ "$1 $2" = "image inspect" ]; then
  name=$(key "${@: -1}")
  file="$state/id-$name"
  [ -f "$file" ] && cat "$file" || exit 1
  if [[ "$3" == "--format" && "$4" == *'{{json .Config}}' ]]; then
    [ ! -f "$state/config-$name" ] || cat "$state/config-$name" || exit 1
  fi
  exit 0
fi
exit 1
)SH";

std::string ContentText(const std::string& image) {
  return "linux/amd64 [\"sha256:" + naim::ComputeSha256Hex("layer of " + image) + "\"]";
}

std::string FakeDockerKey(std::string image) {
  for (char& ch : image) {
    if (ch == '/' || ch == ':') ch = '_';
  }
  return image;
}

class ImageTicketBackend final : public naim::hostd::HostdBackend {
 public:
  explicit ImageTicketBackend(std::string endpoint) : endpoint_(std::move(endpoint)) {}
  FileDecisions* files = nullptr;
  std::map<std::string, std::string> tickets;  // image -> ticket id
  std::string image_source_key;
  std::vector<std::string> requests;
  std::map<std::string, nlohmann::json> ticket_changes;

  nlohmann::json RequestImageTransferTicket(const std::string& requester,
                                            const std::string& source,
                                            const std::string& image) override {
    requests.push_back(requester + ">" + source + ">" + image);
    const auto ticket = tickets.find(image);
    if (ticket == tickets.end()) return {{"status", "not_available"}};
    nlohmann::json issued{{"status", "issued"},
                          {"ticket_id", ticket->second},
                          {"requester_node_name", requester},
                          {"source_node_name", source},
                          {"source_public_key_base64", image_source_key},
                          {"image", image},
                          {"source_endpoint", endpoint_}};
    if (const auto changes = ticket_changes.find(source); changes != ticket_changes.end()) {
      issued.merge_patch(changes->second);
    }
    return issued;
  }
  std::optional<naim::HostAssignment> ClaimNextHostAssignment(
      const std::string&, bool, bool, bool) override { return std::nullopt; }
  bool TransitionClaimedHostAssignment(int, naim::HostAssignmentStatus,
                                       const std::string&) override { return false; }
  bool UpdateHostAssignmentProgress(int, const nlohmann::json&) override { return true; }
  nlohmann::json RequestModelArtifactChunk(const std::string&, const std::string&,
                                           const std::string&, std::uintmax_t,
                                           std::uintmax_t, int) override { return {}; }
  nlohmann::json LoadModelArtifactChunk(const std::string&, int) override { return {}; }
  nlohmann::json RequestModelArtifactManifest(const std::string&, const std::string&,
                                              const std::vector<std::string>&, int) override {
    return {};
  }
  nlohmann::json LoadModelArtifactManifest(const std::string&, int) override { return {}; }
  nlohmann::json RequestFileTransferTicket(const std::string&, const std::string&,
                                           const std::vector<std::string>&, int) override {
    return {};
  }
  nlohmann::json ValidateFileTransferTicket(const std::string&, const std::string&) override {
    if (!files) return {};
    ++files->reads;
    if (files->revoked) return {{"status", "denied"}};
    return {{"status", "valid"}, {"expires_at", "2099-01-01 00:00:00"},
            {"source_paths", {files->root + "/many"}}, {"cache_seconds", files->read_seconds.load()}};
  }
  nlohmann::json RequestFileUploadTicket(const std::string&, const std::string&,
                                         const std::string&, const std::string&,
                                         std::uintmax_t, bool, int) override { return {}; }
  nlohmann::json ValidateFileUploadTicket(const std::string&, const std::string& id) override {
    if (!files) return {};
    ++files->writes;
    if (files->revoked) return {{"status", "denied"}};
    if (id.starts_with("bench-")) {
      std::this_thread::sleep_for(10ms);
      const auto& digest = files->benchmark_digests[id.ends_with("-1") ? 1 : 0];
      return {{"status", "valid"}, {"expires_at", "2099-01-01 00:00:00"},
              {"size_bytes", kBenchmarkFileBytes}, {"sha256", digest},
              {"target_relative_path", "training/" + id},
              {"cache_seconds", id.starts_with("bench-reuse-") ? 2 : 0}};
    }
    return {{"status", "valid"}, {"expires_at", "2099-01-01 00:00:00"},
            {"size_bytes", 16}, {"sha256", naim::ComputeSha256Hex(std::string(16, 'a'))},
            {"target_relative_path", "training/checked.bin"}, {"cache_seconds", 2}};
  }
  void UpsertHostObservation(const naim::HostObservation&) override {}
  void UpsertHostTelemetry(const naim::HostTelemetryFrame&) override {}
  void AppendEvent(const naim::EventRecord&) override {}
  void UpsertDiskRuntimeState(const naim::DiskRuntimeState&) override {}
  std::optional<naim::DiskRuntimeState> LoadDiskRuntimeState(const std::string&,
                                                             const std::string&) override {
    return std::nullopt;
  }

 private:
  std::string endpoint_;
};

std::unique_ptr<naim::hostd::HostdBackend> FileBackend(FileDecisions& decisions) {
  auto backend = std::make_unique<ImageTicketBackend>("");
  backend->files = &decisions;
  return backend;
}

void TestPeerImageCatalog() {
  using Catalog = naim::hostd::HostdPeerImageCatalog;
  Catalog catalog;
  const auto now = std::chrono::steady_clock::now();
  Expect(!catalog.NeedsAnnouncement("b", now),
         "a host without images must announce nothing");
  Expect(catalog.SetLocalImages({"localhost:5000/naim/hostd:abcdef0"}) &&
             !catalog.SetLocalImages({"localhost:5000/naim/hostd:abcdef0"}),
         "only a changed local set is an update");
  std::uint64_t version = 0;
  catalog.LocalImages(&version);
  Expect(catalog.NeedsAnnouncement("b", now), "a new peer must get the local set");
  catalog.MarkAnnounced("b", version, now);
  Expect(!catalog.NeedsAnnouncement("b", now + 1min),
         "an announced set must not go again at once");
  Expect(catalog.NeedsAnnouncement("b", now + Catalog::kReannounceInterval),
         "the set must go again after the interval");
  catalog.SetLocalImages({"localhost:5000/naim/hostd:abcdef0", "localhost:5000/naim/hostd:abcdef1"});
  Expect(catalog.NeedsAnnouncement("b", now + 1min), "a new image must go to the peers at once");
  catalog.MarkAnnounced("b", version + 1, now);
  catalog.ForgetPeer("b");
  Expect(catalog.NeedsAnnouncement("b", now), "a restarted peer must get the set again");
  catalog.SetPeerImages("c", {"localhost:5000/naim/x:abcdef0", "localhost:5000/naim/x:latest",
                              "localhost:5000/naim/x:abcdef0"});
  Expect(catalog.PeerImages("c") == std::vector<std::string>{"localhost:5000/naim/x:abcdef0"},
         "peer images must keep only unique transferable references");
}

void TestPeerImageTransfer() {
  ScopedEnvironment no_pins("NAIM_HOSTD_IMAGE_LAYER_PINS", "{}");
  ScopedEnvironment no_runtime_pins("NAIM_HOSTD_IMAGE_RUNTIME_PINS", "{}");
  TemporaryDirectory temporary;
  const auto bin = temporary.path() / "bin";
  const auto source_docker = temporary.path() / "source-docker";
  const auto target_docker = temporary.path() / "target-docker";
  for (const auto& path : {bin, source_docker, target_docker}) {
    std::filesystem::create_directories(path);
  }
  std::ofstream(bin / "docker") << kFakeDocker;
  std::filesystem::permissions(bin / "docker", std::filesystem::perms::owner_all);

  const std::string image =
      "chainzano.com/naim/naim-cli:f4a823eae08ca3bd8ac650f48406352c0efca1bf-vulkan-amd64";
  const std::string other = "localhost:5000/naim/infer-runtime:f4a823e-arm64";
  const std::string forged = "localhost:5000/naim/web-ui:f4a823e-arm64";
  // The source of `retag` adds the name of `victim` to its archive.
  const std::string retag = "localhost:5000/naim/voice-module:f4a823e-arm64";
  const std::string victim = "localhost:5000/naim/controller:f4a823e-arm64";
  std::ofstream(source_docker / "images")
      << image << "\n" << other << "\n" << forged << "\nlocalhost:5000/naim/hostd:latest\n";
  std::ofstream(source_docker / ("id-" + FakeDockerKey(image))) << ContentText(image) << "\n";
  std::ofstream(source_docker / ("id-" + FakeDockerKey(forged))) << ContentText("x") << "\n";
  std::ofstream(source_docker / ("id-" + FakeDockerKey(retag))) << ContentText(retag) << "\n";
  std::ofstream(source_docker / ("extra-" + FakeDockerKey(retag))) << victim;
  std::filesystem::create_directories(target_docker);
  std::ofstream(target_docker / ("id-" + FakeDockerKey(victim))) << "victim content\n";

  const int source_port = ReservePort(SOCK_STREAM);
  const int target_port = ReservePort(SOCK_STREAM);
  const auto signing_keys = naim::GenerateSigningKeypair();
  const auto signing_key_path = temporary.path() / "image-signing-key";
  std::ofstream(signing_key_path) << signing_keys.private_key_base64 << '\n';
  const auto make_options = [&](const std::string& name) {
    naim::hostd::NaimNodeConfig options;
    options.controller_url = "http://127.0.0.1:1";
    options.node_name = name;
    options.state_root = temporary.path() / (name + "-state");
    if (name == "source") options.host_private_key = signing_key_path.string();
    options.storage_root = (temporary.path() / (name + "-storage")).string();
    std::filesystem::create_directories(options.storage_root);
    return options;
  };
  ScopedEnvironment bind("NAIM_HOSTD_PEER_BIND_ADDRESS", "127.0.0.1");
  ScopedEnvironment advertise("NAIM_HOSTD_PEER_ADVERTISE_ADDRESS", "127.0.0.1");
  ScopedEnvironment mode("NAIM_HOSTD_DISCOVERY_MODE", "udp-unicast");
  ScopedEnvironment peers("NAIM_HOSTD_DISCOVERY_PEERS", "127.0.0.1");
  std::optional<naim::hostd::HostdPeerService> source;
  std::optional<naim::hostd::HostdPeerService> target;
  {
    ScopedEnvironment port("NAIM_HOSTD_PEER_PORT", std::to_string(source_port));
    ScopedEnvironment discovery("NAIM_HOSTD_DISCOVERY_PORT", std::to_string(ReservePort(SOCK_DGRAM)));
    ScopedEnvironment docker("NAIM_HOSTD_PEER_DOCKER",
                             "NAIM_FAKE_DOCKER_STATE='" + source_docker.string() + "' '" +
                                 (bin / "docker").string() + "'");
    source.emplace(make_options("source"));
  }
  {
    ScopedEnvironment port("NAIM_HOSTD_PEER_PORT", std::to_string(target_port));
    ScopedEnvironment discovery("NAIM_HOSTD_DISCOVERY_PORT", std::to_string(ReservePort(SOCK_DGRAM)));
    ScopedEnvironment limit("NAIM_HOSTD_PEER_MAX_DISCOVERED_NODES", "1");
    ScopedEnvironment docker("NAIM_HOSTD_PEER_DOCKER", "false");
    target.emplace(make_options("target"));
  }
  source->Start();
  target->Start();
  WaitForListener(source_port);
  WaitForListener(target_port);
  const auto post = [](const int port, const std::string& path, const std::string& body) {
    const int socket = Connect(port);
    Expect(socket >= 0, "image test could not connect");
    SendText(socket, "POST " + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: "
                     "application/json\r\nContent-Length: " + std::to_string(body.size()) +
                     "\r\n\r\n" + body);
    const auto response = ReadResponse(socket);
    close(socket);
    return response;
  };

  // A new image set goes to each known peer; the peer lists it in its state.
  const std::string source_endpoint = "http://127.0.0.1:" + std::to_string(source_port);
  const std::string target_endpoint = "http://127.0.0.1:" + std::to_string(target_port);
  target->RecordPeerForTesting("source", "127.0.0.1", source_endpoint,
                               source->InstanceIdForTesting());
  source->RecordPeerForTesting("target", "127.0.0.1", target_endpoint);
  source->ScanLocalImagesForTesting();
  const auto peer_state = [&] {
    target->FlushPeerStateForTesting();
    return ReadStateFile(temporary.path() / "target-state" / "peer-discovery.json");
  };
  const auto source_images = [&] {
    const auto state = peer_state();
    for (const auto& peer : state.at("peers")) {
      if (peer.at("peer_node_name") == "source") return peer.at("images");
    }
    throw std::runtime_error("the source peer was absent from discovery state");
  };
  const auto announce = [&](const nlohmann::json& body) {
    return post(target_port, "/peer/v1/images/announce", body.dump());
  };
  const auto expected = nlohmann::json::array({image, other, forged});
  Expect(source_images() == expected,
         "the peer did not record the announced release images only");
  Expect(announce({{"node_name", "stranger"}, {"images", {image}}})
             .find(" 403 ") != std::string::npos,
         "an unknown host could announce images");
  Expect(announce({{"node_name", "source"}, {"images", {other}},
                   {"instance_id", target->InstanceIdForTesting()}})
             .find(" 403 ") != std::string::npos && source_images() == expected,
         "an announcement for another instance changed the image catalogue");

  target->RecordPeerForTesting("source", "127.0.0.1", source_endpoint,
                               source->InstanceIdForTesting());
  Expect(source_images() == expected,
         "a repeated discovery record lost the current image catalogue");
  target->RecordPeerForTesting("source", "127.0.0.2", source_endpoint,
                               source->InstanceIdForTesting());
  Expect(source_images() == expected,
         "a second interface of the same peer cleared the image catalogue");
  target->RecordPeerForTesting("source", "127.0.0.1", target_endpoint,
                               source->InstanceIdForTesting());
  Expect(source_images().empty(),
         "a changed endpoint inherited the previous image catalogue");
  const auto legacy_announcement = nlohmann::json{{"node_name", "source"}, {"images", {image}}};
  Expect(announce(legacy_announcement).find(" 200 ") != std::string::npos &&
             source_images() == nlohmann::json::array({image}),
         "a fresh announcement without an instance id did not restore image discovery");

  target->RecordPeerForTesting("next", "127.0.0.1", target_endpoint);
  const auto after_eviction = peer_state();
  Expect(after_eviction.at("peers").size() == 1 &&
             after_eviction.at("peers").front().at("peer_node_name") == "next",
         "the discovery cap did not evict the earlier peer");
  Expect(announce({{"node_name", "next"}, {"images", {image}},
                   {"instance_id", source->InstanceIdForTesting()}})
             .find(" 403 ") != std::string::npos,
         "an announcement identified an instance missing from discovery");
  target->RecordPeerForTesting("source", "127.0.0.1", target_endpoint,
                               source->InstanceIdForTesting());
  Expect(source_images().empty(),
         "a rediscovered peer kept the image catalogue of its evicted record");
  Expect(announce(legacy_announcement).find(" 200 ") != std::string::npos &&
             source_images() == nlohmann::json::array({image}),
         "the rediscovered peer could not advertise its current images");
  target->RecordPeerForTesting("source", "127.0.0.1", target_endpoint, "new-instance");
  Expect(source_images().empty() &&
             announce({{"node_name", "source"}, {"images", {image}},
                       {"instance_id", source->InstanceIdForTesting()}})
                     .find(" 403 ") != std::string::npos &&
             source_images().empty(),
         "a late announcement restored the image catalogue after a restart");

  // The source streams an image only for a ticket of that image.
  source->AuthorizeImageForTesting("ticket-image", image);
  source->AuthorizeImageForTesting("ticket-forged", forged);
  source->AuthorizeImageForTesting("ticket-other", other);
  const auto exported = post(source_port, "/peer/v1/images/export",
                             nlohmann::json{{"ticket_id", "ticket-image"}, {"image", image}}.dump());
  Expect(exported.find(" 200 ") != std::string::npos &&
             exported.find("X-Naim-Image-Content: " +
                           naim::PeerImagePolicy::ContentId(ContentText(image))) !=
                 std::string::npos &&
             exported.find("\"RepoTags\":[\"" + image + "\"]") != std::string::npos,
         "the source did not stream the image: " + exported.substr(0, 300));
  Expect(post(source_port, "/peer/v1/images/export",
              nlohmann::json{{"ticket_id", "ticket-image"}, {"image", other}}.dump())
                 .find(" 403 ") != std::string::npos,
         "a ticket of one image exported another image");
  Expect(post(source_port, "/peer/v1/images/export",
              nlohmann::json{{"ticket_id", "ticket-other"}, {"image", other}}.dump())
                 .find(" 404 ") != std::string::npos,
         "an image that the source does not have was not refused");

  // The target selects a valid discovered peer before requesting its ticket.
  const auto state_root = temporary.path() / "requester-state";
  std::filesystem::create_directories(state_root);
  const auto peer_record = [&](const std::string& name, const int rtt) {
    return nlohmann::json{{"peer_node_name", name}, {"tcp_reachable", true},
                          {"rtt_ms", rtt}, {"peer_endpoint", source_endpoint},
                          {"images", {image, forged}}};
  };
  const auto near_peer = peer_record("source", 1);
  const auto far_peer = peer_record("far", 9);
  auto down = peer_record("down", 1);
  down["tcp_reachable"] = false;
  auto bad_name = peer_record("bad-name", 1);
  bad_name["peer_node_name"] = 42;
  auto bad_reachability = peer_record("bad-reachability", 1);
  bad_reachability["tcp_reachable"] = "true";
  auto bad_endpoint = peer_record("bad-endpoint", 1);
  bad_endpoint["peer_endpoint"] = nlohmann::json::array();
  auto missing_port = peer_record("missing-port", 1);
  missing_port["peer_endpoint"] = "http://127.0.0.1";
  auto extra_path = peer_record("extra-path", 1);
  extra_path["peer_endpoint"] = source_endpoint + "/unrelated";
  const auto write_peers = [&](const nlohmann::json& peers) {
    std::ofstream(state_root / "peer-discovery.json")
        << nlohmann::json{{"peers", peers}}.dump();
  };
  const auto candidates = nlohmann::json::array(
      {far_peer, down, bad_name, bad_reachability, bad_endpoint, missing_port, extra_path,
       near_peer});
  write_peers(candidates);
  using PeerCandidate = naim::hostd::HostdPeerImageSupport::Candidate;
  Expect(naim::hostd::HostdPeerImageSupport::PeersWithImage(
             nlohmann::json::parse(std::ifstream(state_root / "peer-discovery.json")), image) ==
             std::vector<PeerCandidate>{{"source", source_endpoint}, {"far", source_endpoint}},
         "peer selection must skip malformed entries and put the nearest peer first");

  ScopedEnvironment path("PATH", bin.string() + ":" + std::string(std::getenv("PATH")));
  ScopedEnvironment target_state_env("NAIM_FAKE_DOCKER_STATE", target_docker.string());
  ImageTicketBackend backend(source_endpoint);
  backend.image_source_key = signing_keys.public_key_base64;
  backend.tickets = {{image, "ticket-image"}, {forged, "ticket-forged"}, {retag, "ticket-retag"}};
  source->AuthorizeImageForTesting("ticket-retag", retag);
  const naim::hostd::HostdCommandSupport commands;
  const naim::hostd::HostdPeerImageSupport support(commands);
  const naim::hostd::HostdPeerImageSupport::Source peer_source{&backend, "target", state_root};
  const auto load_attempts = target_docker / "load-attempts";
  const auto image_file = target_docker / ("id-" + FakeDockerKey(image));
  const auto near_request = "target>source>" + image;
  const auto far_request = "target>far>" + image;
  write_peers(nlohmann::json::array({near_peer}));
  for (const auto& change : {nlohmann::json{{"status", "not_available"}},
                             nlohmann::json{{"ticket_id", ""}},
                             nlohmann::json{{"requester_node_name", nullptr}},
                             nlohmann::json{{"requester_node_name", "other-requester"}},
                             nlohmann::json{{"source_node_name", nullptr}},
                             nlohmann::json{{"source_node_name", "other-source"}},
                             nlohmann::json{{"source_public_key_base64", ""}},
                             nlohmann::json{{"source_public_key_base64",
                                             naim::GenerateSigningKeypair().public_key_base64}},
                             nlohmann::json{{"image", nullptr}},
                             nlohmann::json{{"image", other}},
                             nlohmann::json{{"source_endpoint", nullptr}},
                             nlohmann::json{{"source_endpoint", target_endpoint}}}) {
    backend.requests.clear();
    backend.ticket_changes["source"] = change;
    Expect(!support.LoadFromPeers(image, peer_source, 0s) &&
               backend.requests == std::vector<std::string>{near_request} &&
               !std::filesystem::exists(load_attempts) && !std::filesystem::exists(image_file),
           "an incomplete or mismatched image ticket reached Docker");
  }

  write_peers(candidates);
  backend.requests.clear();
  backend.ticket_changes["source"] = {{"source_endpoint", target_endpoint}};
  Expect(support.LoadFromPeers(image, peer_source, 0s) &&
             backend.requests == std::vector<std::string>{near_request, far_request} &&
             std::filesystem::exists(load_attempts) && std::filesystem::exists(image_file),
         "the next peer did not load the image after the nearest ticket was refused");
  backend.ticket_changes.clear();
  write_peers(nlohmann::json::array({near_peer}));
  Expect(!support.LoadFromPeers(forged, peer_source, 0s) &&
             !std::filesystem::exists(target_docker / ("id-" + FakeDockerKey(forged))),
         "Docker inspection did not reject a tag that differed from the signed content");
  auto retag_peer = near_peer;
  retag_peer["images"] = {retag};
  write_peers(nlohmann::json::array({retag_peer}));
  Expect(!support.LoadFromPeers(retag, peer_source, 0s) &&
             !std::filesystem::exists(target_docker / ("id-" + FakeDockerKey(retag))),
         "an archive that names another image was loaded");
  {
    std::ifstream victim_file(target_docker / ("id-" + FakeDockerKey(victim)));
    std::string victim_content;
    std::getline(victim_file, victim_content);
    Expect(victim_content == "victim content", "an archive from a peer replaced another local tag");
  }
  Expect(!support.LoadFromPeers("localhost:5000/naim/hostd:latest", peer_source, 0s),
         "a mutable tag was loaded from a peer");
  write_peers(nlohmann::json::array({near_peer}));
  const auto pinned_content = naim::PeerImagePolicy::ContentId(ContentText(image));
  const auto other_content = naim::PeerImagePolicy::ContentId(ContentText(other));
  const auto set_pins = [](const std::string& tag, const std::string& digest) {
    return nlohmann::json{{tag, digest}}.dump();
  };
  const auto expect_pin_error = [](const auto& operation, const std::string& message) {
    bool rejected = false;
    try {
      operation();
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    Expect(rejected, message);
  };
  const auto download_again = [&](const naim::hostd::HostdPeerImageSupport& reader) {
    source->AuthorizeImageForTesting("ticket-image", image);
    return reader.LoadFromPeers(image, peer_source, 0s);
  };
  const auto valid_pins = set_pins(image, pinned_content);
  {
    ScopedEnvironment pins("NAIM_HOSTD_IMAGE_LAYER_PINS", valid_pins);
    const naim::hostd::HostdPeerImageSupport pinned(commands);
    const naim::hostd::HostdComposeRuntimeSupport compose(commands, pinned);
    compose.EnsureImageAvailable(image, nullptr);
    std::filesystem::remove(image_file);
    Expect(download_again(pinned) && std::filesystem::exists(image_file),
           "a peer with matching pinned layer content did not load");
  }

  {
    ScopedEnvironment pins("NAIM_HOSTD_IMAGE_LAYER_PINS", valid_pins);
    const naim::hostd::HostdPeerImageSupport pinned(commands);
    const auto changed_layer = source_docker / "changed-layer";
    std::ofstream(changed_layer) << "change fixture";
    std::filesystem::remove(image_file);
    const auto loads_before = std::filesystem::file_size(load_attempts);
    Expect(!download_again(pinned) && !std::filesystem::exists(image_file) &&
               std::filesystem::file_size(load_attempts) == loads_before,
           "a signed archive containing changed layer bytes reached Docker");
    std::filesystem::remove(changed_layer);
    Expect(download_again(pinned), "the genuine layer did not load");
  }

  {
    ScopedEnvironment pins("NAIM_HOSTD_IMAGE_LAYER_PINS", set_pins(image, other_content));
    const naim::hostd::HostdPeerImageSupport pinned(commands);
    const naim::hostd::HostdComposeRuntimeSupport compose(commands, pinned);
    expect_pin_error([&] { compose.EnsureImageAvailable(image, nullptr); },
                     "Compose accepted a cached image whose layers did not match its pin");
    {
      std::ifstream cached(image_file);
      std::string cached_content;
      std::getline(cached, cached_content);
      Expect(cached_content == ContentText(image),
             "a pin mismatch removed or changed the existing image");
    }
    std::filesystem::remove(image_file);
    Expect(!download_again(pinned) && !std::filesystem::exists(image_file),
           "peer agreement overrode the local layer pin");

    // A cold Compose request can recover through a matching registry image.
    const auto registry = target_docker / "registry";
    std::ofstream(registry) << ContentText(other) << "\n";
    source->AuthorizeImageForTesting("ticket-image", image);
    const auto loads_before = std::filesystem::file_size(load_attempts);
    compose.EnsureImageAvailable(image, &peer_source);
    Expect(std::filesystem::file_size(load_attempts) == loads_before &&
               pinned.LocalImageAvailable(image),
           "Compose did not recover from a rejected peer through the registry");
    std::filesystem::remove(image_file);
    std::ofstream(registry) << ContentText(image) << "\n";
    expect_pin_error([&] { compose.EnsureImageAvailable(image, nullptr); },
                     "Compose accepted a registry image that did not match the pin");
    Expect(std::filesystem::exists(image_file), "the registry fixture did not supply the tag");
    std::filesystem::remove(image_file);
    std::filesystem::remove(registry);
  }

  const auto duplicate = valid_pins.substr(0, valid_pins.size() - 1) + "," + valid_pins.substr(1);
  for (const auto& invalid : {std::string("not-json"),
                              set_pins(image, "sha256:short"),
                              set_pins("localhost:5000/naim/hostd:latest", pinned_content),
                              duplicate}) {
    ScopedEnvironment pins("NAIM_HOSTD_IMAGE_LAYER_PINS", invalid);
    const auto requests_before = backend.requests.size();
    const auto loads_before = std::filesystem::file_size(load_attempts);
    expect_pin_error([&] {
      const naim::hostd::HostdPeerImageSupport misconfigured(commands);
      download_again(misconfigured);
    }, "Hostd accepted an invalid layer pin configuration");
    Expect(backend.requests.size() == requests_before &&
               std::filesystem::file_size(load_attempts) == loads_before &&
               !std::filesystem::exists(image_file),
           "Hostd started an image transfer with an invalid layer pin configuration");
  }

  {
    ScopedEnvironment pins("NAIM_HOSTD_IMAGE_LAYER_PINS", set_pins(other, other_content));
    const naim::hostd::HostdPeerImageSupport unpinned(commands);
    Expect(download_again(unpinned) && std::filesystem::exists(image_file),
           "an unrelated layer pin stopped the ordinary image transfer");
  }
  {
    const std::string config = R"({"Entrypoint":["/usr/bin/fixture"],"Cmd":["serve"],"User":"1000"})";
    const std::string changed = R"({"Entrypoint":["/usr/bin/fixture"],"Cmd":["inspect"],"User":"1000"})";
    const auto runtime_pin = naim::PeerImagePolicy::RuntimeId(pinned_content, config);
    Expect(!runtime_pin.empty(), "the known runtime configuration did not produce a pin");
    ScopedEnvironment pins("NAIM_HOSTD_IMAGE_RUNTIME_PINS", set_pins(image, runtime_pin));
    const naim::hostd::HostdPeerImageSupport pinned(commands);
    const naim::hostd::HostdComposeRuntimeSupport compose(commands, pinned);
    const auto config_file = target_docker / ("config-" + FakeDockerKey(image));
    const auto source_config_file = source_docker / ("config-" + FakeDockerKey(image));

    std::filesystem::remove(image_file);
    std::ofstream(source_config_file) << config << "\n";
    source->AuthorizeImageForTesting("ticket-image", image);
    const auto loads_before = std::filesystem::file_size(load_attempts);
    compose.EnsureImageAvailable(image, &peer_source);
    const auto loads_after = std::filesystem::file_size(load_attempts);
    Expect(loads_after > loads_before && std::filesystem::exists(image_file),
           "Compose did not load a peer image with matching runtime configuration");
    compose.EnsureImageAvailable(image, nullptr);
    Expect(std::filesystem::file_size(load_attempts) == loads_after,
           "Compose reloaded a cached image whose runtime pin matched");
    {
      ScopedEnvironment conflict("NAIM_HOSTD_IMAGE_LAYER_PINS", set_pins(image, other_content));
      expect_pin_error([&] { compose.EnsureImageAvailable(image, nullptr); },
                       "a matching runtime pin overrode a conflicting layer pin");
    }
    {
      ScopedEnvironment both("NAIM_HOSTD_IMAGE_LAYER_PINS", valid_pins);
      compose.EnsureImageAvailable(image, nullptr);
    }

    std::ofstream(config_file) << changed << "\n";
    expect_pin_error([&] { compose.EnsureImageAvailable(image, nullptr); },
                     "Compose used a cached image with changed runtime configuration");
    Expect(std::filesystem::exists(image_file),
           "a runtime pin mismatch removed the cached image");
    std::filesystem::remove(image_file);
    std::ofstream(source_config_file) << changed << "\n";
    Expect(!download_again(pinned) && !std::filesystem::exists(image_file) &&
               std::filesystem::file_size(load_attempts) == loads_after,
           "matching layers hid a mismatch in the peer image runtime configuration");

    std::filesystem::remove(source_config_file);
    Expect(!download_again(pinned) && !std::filesystem::exists(image_file),
           "a peer image with no reported runtime configuration was accepted");

    std::ofstream(config_file) << changed << "\n";
    const auto registry = target_docker / "registry";
    const auto registry_config = target_docker / "registry-config";
    std::ofstream(registry) << ContentText(image) << "\n";
    std::ofstream(registry_config) << config << "\n";
    source->AuthorizeImageForTesting("ticket-image", image);
    compose.EnsureImageAvailable(image, &peer_source);
    Expect(pinned.LocalImageAvailable(image),
           "Compose did not recover from the runtime mismatch through the registry");
    std::filesystem::remove(image_file);
    std::ofstream(registry_config) << changed << "\n";
    expect_pin_error([&] { compose.EnsureImageAvailable(image, nullptr); },
                     "Compose accepted a registry image with changed runtime configuration");

    std::ifstream unrelated(target_docker / ("id-" + FakeDockerKey(victim)));
    std::string unrelated_content;
    std::getline(unrelated, unrelated_content);
    Expect(unrelated_content == "victim content",
           "a runtime pin mismatch removed or changed another tag");
  }
  source->Stop();
  target->Stop();
}
#endif

}  // namespace

int hostd_peer_service_tests() {
#if !defined(_WIN32)
  TestPeerResourceBounds();
  TestPeerConfiguration();
  TestShutdownAfterStateWriteFailure();
  TestScopedFileTransfers();
  TestPeerImageCatalog();
  TestPeerImageTransfer();
  std::cout << "ok: hostd-peer-resource-bounds\n";
#else
  std::cout << "ok: hostd-peer-resource-bounds-skipped-on-windows\n";
#endif
  return 0;
}
