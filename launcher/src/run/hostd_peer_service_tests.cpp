#include "naim/security/crypto_utils.h"
#include "run/hostd_peer_service.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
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

  naim::launcher::HostdRunOptions options;
  options.controller_url = "http://127.0.0.1:1";
  options.node_name = "peer-test-local";
  options.state_root = temporary.path() / "state";
  options.storage_root = (temporary.path() / "storage").string();
  std::filesystem::create_directories(options.storage_root);

  naim::launcher::HostdPeerService service(std::move(options));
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
      naim::launcher::HostdPeerService service({});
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
  naim::launcher::HostdRunOptions options;
  options.state_root = temporary.path() / "blocked-state";
  std::ofstream(options.state_root) << "a file cannot contain peer state";
  {
    naim::launcher::HostdPeerService service(options);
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
  naim::launcher::HostdRunOptions options;
  options.controller_url = "http://127.0.0.1:1";
  options.node_name = "file-publication-fixture";
  options.state_root = temporary.path() / "state";
  options.storage_root = (temporary.path() / "storage").string();
  std::filesystem::create_directories(options.storage_root);
  naim::launcher::HostdPeerService service(options);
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
                    {{{"relative_path", "training/artifacts/v2/test/empty"},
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
  const auto start = exchange(
      "batch-start",
      nlohmann::json{{"ticket_id", "batch"}, {"manifest", batch}}.dump());
  Expect(start.find(" 200 ") != std::string::npos &&
             start.find("ready") != std::string::npos,
         "The peer did not accept an exact authorized batch manifest.");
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
  service.Stop();
}

#endif

}  // namespace

int hostd_peer_service_tests() {
#if !defined(_WIN32)
  TestPeerResourceBounds();
  TestPeerConfiguration();
  TestShutdownAfterStateWriteFailure();
  TestScopedFileTransfers();
  std::cout << "ok: hostd-peer-resource-bounds\n";
#else
  std::cout << "ok: hostd-peer-resource-bounds-skipped-on-windows\n";
#endif
  return 0;
}
