#include "naim/host/peer/batch_encoding.h"
#include "naim/host/peer/hostd_peer_service.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <stdexcept>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "naim/host/app/hostd_controller_transport_support.h"
#include "naim/host/backend/http_hostd_backend.h"
#include "naim/host/backend/http_hostd_backend_support.h"
#include "naim/runtime/peer_image_policy.h"
#include "naim/security/crypto_utils.h"
#include "naim/storage/file_batch.h"
#include "naim/storage/upload_paths.h"

namespace naim::hostd {

namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxPeerHeaderBytes = 64U * 1024U;
constexpr std::size_t kMaxPeerHealthResponseBytes = 128U * 1024U;
constexpr std::size_t kMaxPeerTransferChunkBytes = 64U * 1024U * 1024U;
constexpr std::size_t kMaxTicketSourcePaths = 256;
constexpr std::size_t kMaxTicketSourcePathBytes = 64U * 1024U;
constexpr std::chrono::seconds kPeerStateWriteInterval{1};
constexpr std::chrono::seconds kDiscoveryJoinInterval{10};
constexpr std::chrono::seconds kLocalImageScanInterval{15};
std::array<std::mutex, 64> upload_locks;
std::mutex &UploadLock(const std::filesystem::path &target) {
  return upload_locks[std::hash<std::string>{}(target.string()) %
                      upload_locks.size()];
}

std::filesystem::path UploadPartPath(const std::filesystem::path &target,
                                     const std::string &ticket) {
  return target.string() + ".part." +
         naim::ComputeSha256Hex(ticket).substr(0, 32);
}
std::optional<json> ExistingUpload(const std::filesystem::path &target,
                                   bool if_missing, std::uintmax_t size,
                                   const std::string &sha256, int *status) {
  if (!if_missing || !std::filesystem::exists(target))
    return std::nullopt;
  auto expected = sha256;
  std::transform(expected.begin(), expected.end(), expected.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  if (std::filesystem::is_symlink(target) ||
      !std::filesystem::is_regular_file(target) ||
      std::filesystem::file_size(target) != size ||
      naim::ComputeFileSha256Hex(target.string()) != expected) {
    *status = 409;
    return json{
        {"status", "existing_file_mismatch"},
        {"message",
         "The stored file differs from the requested content version."}};
  }
  return json{{"status", "already_exists"}, {"target_path", target.string()}};
}

bool EnvFlagEnabled(const char* name, bool fallback) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') {
    return fallback;
  }
  std::string value(raw);
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value == "1" || value == "yes" || value == "true" || value == "on";
}

int EnvInt(const char* name, int fallback) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') {
    return fallback;
  }
  return std::stoi(raw);
}

std::size_t EnvSize(const char* name, std::size_t fallback, std::size_t maximum) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') {
    return fallback;
  }
  const unsigned long long parsed = std::stoull(raw);
  if (parsed == 0 || parsed > maximum) {
    throw std::invalid_argument(
        std::string(name) + " must be between 1 and " + std::to_string(maximum));
  }
  return static_cast<std::size_t>(parsed);
}

std::string EnvString(const char* name, const std::string& fallback) {
  const char* raw = std::getenv(name);
  return raw == nullptr || *raw == '\0' ? fallback : std::string(raw);
}

std::string TrimCopy(std::string value) {
  const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  });
  const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  }).base();
  if (first >= last) {
    return {};
  }
  return std::string(first, last);
}

std::string NormalizeControllerUrl(std::string value) {
  value = TrimCopy(std::move(value));
  while (value.size() > 1 && value.back() == '/') {
    value.pop_back();
  }
  return value;
}

bool IsPrivateIpv4(const std::string& address) {
  std::istringstream input(address);
  std::string octet_text;
  std::vector<int> octets;
  while (std::getline(input, octet_text, '.')) {
    if (octet_text.empty()) {
      return false;
    }
    octets.push_back(std::stoi(octet_text));
  }
  if (octets.size() != 4) {
    return false;
  }
  return octets[0] == 10 ||
         (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) ||
         (octets[0] == 192 && octets[1] == 168);
}

struct ParsedUrl {
  std::string host;
  int port = 80;
};

ParsedUrl ParseHttpUrl(const std::string& url) {
  std::string target = url;
  if (target.rfind("http://", 0) == 0) {
    target = target.substr(7);
  }
  const std::size_t slash = target.find('/');
  if (slash != std::string::npos) {
    target = target.substr(0, slash);
  }
  ParsedUrl parsed;
  const std::size_t colon = target.rfind(':');
  if (colon == std::string::npos) {
    parsed.host = target;
  } else {
    parsed.host = target.substr(0, colon);
    parsed.port = std::stoi(target.substr(colon + 1));
  }
  return parsed;
}

std::string HttpReason(int status_code) {
  if (status_code == 200) {
    return "OK";
  }
  if (status_code == 400) {
    return "Bad Request";
  }
  if (status_code == 403) {
    return "Forbidden";
  }
  if (status_code == 404) {
    return "Not Found";
  }
  if (status_code == 408) {
    return "Request Timeout";
  }
  if (status_code == 413) {
    return "Content Too Large";
  }
  if (status_code == 431) {
    return "Request Header Fields Too Large";
  }
  if (status_code == 503) {
    return "Service Unavailable";
  }
  return "Internal Server Error";
}

std::time_t ParseSqlTimestampUtc(const std::string& value) {
  if (value.empty()) {
    return 0;
  }
  std::tm tm{};
  std::istringstream input(value);
  input >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
  if (input.fail()) {
    return 0;
  }
#if defined(_WIN32)
  return _mkgmtime(&tm);
#else
  return timegm(&tm);
#endif
}

bool SendAll(int fd, const char* data, std::size_t size) {
  std::size_t sent = 0;
  while (sent < size) {
    const ssize_t count = naim::platform::SendSocket(fd, data + sent, size - sent);
    if (count <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(count);
  }
  return true;
}

void ApplyHttpClientTimeouts(int fd) {
#if !defined(_WIN32)
  timeval timeout{};
  timeout.tv_sec = 30;
  timeout.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#else
  (void)fd;
#endif
}

std::size_t ExpectedPeerRequestBytes(const std::string& request_data) {
  const std::size_t headers_end = request_data.find("\r\n\r\n");
  if (headers_end == std::string::npos) {
    return 0;
  }
  std::size_t content_length = 0;
  bool content_length_seen = false;
  std::istringstream headers(request_data.substr(0, headers_end));
  std::string line;
  std::getline(headers, line);
  while (std::getline(headers, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::size_t separator = line.find(':');
    if (separator == std::string::npos) {
      continue;
    }
    std::string name = line.substr(0, separator);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) {
      return static_cast<char>(std::tolower(ch));
    });
    const std::string value = TrimCopy(line.substr(separator + 1));
    if (name == "transfer-encoding" && !value.empty() && value != "identity") {
      throw std::invalid_argument("chunked peer requests are not supported");
    }
    if (name != "content-length") {
      continue;
    }
    std::size_t parsed = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (value.empty() || result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
      throw std::invalid_argument("invalid peer request content length");
    }
    if (content_length_seen && parsed != content_length) {
      throw std::invalid_argument("conflicting peer request content lengths");
    }
    content_length = parsed;
    content_length_seen = true;
  }
  const std::size_t header_bytes = headers_end + 4;
  if (content_length > std::numeric_limits<std::size_t>::max() - header_bytes) {
    throw std::invalid_argument("peer request content length overflows size limit");
  }
  if (content_length > kMaxPeerTransferChunkBytes) {
    return kMaxPeerHeaderBytes + kMaxPeerTransferChunkBytes + 1;
  }
  return header_bytes + content_length;
}

class LauncherHostdBackendSupport final : public naim::hostd::IHttpHostdBackendSupport {
 public:
  nlohmann::json SendControllerJsonRequest(
      const std::string& controller_url,
      const std::string& method,
      const std::string& path,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers = {}) const override {
    return naim::hostd::controller_transport_support::SendControllerJsonRequest(
        controller_url,
        method,
        path,
        payload,
        headers);
  }

  naim::HostAssignment ParseAssignmentPayload(const nlohmann::json& payload) const override {
    return naim::hostd::controller_transport_support::ParseAssignmentPayload(payload);
  }

  nlohmann::json BuildHostObservationPayload(
      const naim::HostObservation& observation) const override {
    return naim::hostd::controller_transport_support::BuildHostObservationPayload(observation);
  }

  nlohmann::json BuildHostTelemetryPayload(
      const naim::HostTelemetryFrame& frame) const override {
    return naim::hostd::controller_transport_support::BuildHostTelemetryPayload(frame);
  }

  nlohmann::json BuildDiskRuntimeStatePayload(
      const naim::DiskRuntimeState& state) const override {
    return naim::hostd::controller_transport_support::BuildDiskRuntimeStatePayload(state);
  }

  naim::DiskRuntimeState ParseDiskRuntimeStatePayload(
      const nlohmann::json& payload) const override {
    return naim::hostd::controller_transport_support::ParseDiskRuntimeStatePayload(payload);
  }

  std::string Trim(const std::string& value) const override {
    return naim::hostd::controller_transport_support::Trim(value);
  }
};

}  // namespace

HostdPeerService::HostdPeerService(NaimNodeConfig options)
    : options_(std::move(options)),
      max_discovered_peers_(
          EnvSize("NAIM_HOSTD_PEER_MAX_DISCOVERED_NODES", 1024, 65536)),
      peer_idle_ttl_(EnvSize("NAIM_HOSTD_PEER_IDLE_TTL_SECONDS", 300, 86400)),
      max_transfer_tickets_(
          EnvSize("NAIM_HOSTD_PEER_MAX_TRANSFER_TICKETS", 256, 65536)),
      connection_limiter_(EnvSize("NAIM_HOSTD_PEER_MAX_CONNECTIONS", 8, 256)),
      image_exporter_(EnvString("NAIM_HOSTD_PEER_DOCKER", "docker")) {
  instance_id_ = naim::RandomTokenBase64(12);
  enabled_ = EnvFlagEnabled("NAIM_HOSTD_PEER_ENABLED", true);
  peer_port_ = EnvInt("NAIM_HOSTD_PEER_PORT", peer_port_);
  discovery_port_ = EnvInt("NAIM_HOSTD_DISCOVERY_PORT", discovery_port_);
  discovery_group_ = EnvString("NAIM_HOSTD_DISCOVERY_GROUP", discovery_group_);
  peer_cluster_id_ = TrimCopy(EnvString("NAIM_HOSTD_PEER_CLUSTER_ID", {}));
  bind_address_ = EnvString("NAIM_HOSTD_PEER_BIND_ADDRESS", bind_address_);
  advertised_address_ = EnvString("NAIM_HOSTD_PEER_ADVERTISE_ADDRESS", {});
  discovery_mode_ = EnvString("NAIM_HOSTD_DISCOVERY_MODE", discovery_mode_);
  const auto valid_address = [](const std::string& text, bool allow_any) {
    in_addr address{};
    const bool parsed = inet_pton(AF_INET, text.c_str(), &address) == 1;
    const auto host = ntohl(address.s_addr);
    if (!parsed || (host & 0xf0000000U) == 0xe0000000U ||
        (!allow_any && host == 0) || host == 0xffffffffU) {
      throw std::runtime_error("invalid hostd peer IPv4 configuration");
    }
  };
  valid_address(bind_address_, true);
  if (advertised_address_.empty() && bind_address_ != "0.0.0.0") {
    advertised_address_ = bind_address_;
  }
  if (!advertised_address_.empty()) {
    valid_address(advertised_address_, false);
  }
  if (discovery_mode_ != "udp-multicast" && discovery_mode_ != "udp-unicast" &&
      discovery_mode_ != "off") {
    throw std::runtime_error("unsupported hostd peer discovery mode");
  }
  std::istringstream peers(EnvString("NAIM_HOSTD_DISCOVERY_PEERS", {}));
  std::string peer;
  while (std::getline(peers, peer, ',')) {
    peer = TrimCopy(peer);
    valid_address(peer, false);
    if (discovery_peers_.size() >= 128) {
      throw std::runtime_error("too many hostd discovery peers");
    }
    discovery_peers_.push_back(peer);
  }
  if (discovery_mode_ == "udp-unicast" && discovery_peers_.empty()) {
    throw std::runtime_error("unicast discovery requires configured peers");
  }
}

HostdPeerService::~HostdPeerService() noexcept {
  try {
    Stop();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "hostd peer shutdown failed: %s\n", error.what());
  } catch (...) {
    std::fprintf(stderr, "hostd peer shutdown failed with an unknown error\n");
  }
}

void HostdPeerService::Start() {
  if (!enabled_ || options_.controller_url.empty()) {
    return;
  }
  stop_requested_ = false;
  if (discovery_mode_ != "off") {
    beacon_thread_ = std::thread([this]() { BeaconLoop(); });
    listen_thread_ = std::thread([this]() { ListenLoop(); });
    image_thread_ = std::thread([this]() { ImageLoop(); });
  }
  http_thread_ = std::thread([this]() { HttpLoop(); });
}

void HostdPeerService::Stop() {
  stop_requested_ = true;
#if !defined(_WIN32)
  {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(static_cast<uint16_t>(discovery_port_));
      inet_pton(
          AF_INET,
          bind_address_ == "0.0.0.0" ? "127.0.0.1" : bind_address_.c_str(),
          &addr.sin_addr);
      const char wake = '\n';
      sendto(fd, &wake, 1, 0, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
      close(fd);
    }
  }
#endif
  if (beacon_thread_.joinable()) {
    beacon_thread_.join();
  }
  if (listen_thread_.joinable()) {
    listen_thread_.join();
  }
  if (image_thread_.joinable()) {
    image_thread_.join();
  }
  if (http_thread_.joinable()) {
    http_thread_.join();
  }
  {
    std::unique_lock<std::mutex> lock(active_connections_mutex_);
    active_connections_cv_.wait(
        lock, [this]() { return connection_limiter_.active() == 0; });
  }
  WritePeerState(true);
}

std::string HostdPeerService::CurrentTimestamp() const {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  if (localtime_s(&tm, &now) != 0) {
    return {};
  }
#else
  if (localtime_r(&now, &tm) == nullptr) {
    return {};
  }
#endif
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
    return {};
  }
  return buffer;
}

// The private IPv4 addresses of the interfaces that are up and have a link,
// in kernel order. An interface without carrier (at boot) is not listed yet.
std::vector<std::pair<std::string, std::string>> HostdPeerService::LocalInterfaceAddresses()
    const {
  std::vector<std::pair<std::string, std::string>> result;
#if !defined(_WIN32)
  ifaddrs* interfaces = nullptr;
  if (getifaddrs(&interfaces) != 0) {
    return result;
  }
  for (const ifaddrs* item = interfaces; item != nullptr; item = item->ifa_next) {
    constexpr unsigned int kLinkUp = IFF_UP | IFF_RUNNING;
    if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET ||
        (item->ifa_flags & kLinkUp) != kLinkUp || (item->ifa_flags & IFF_LOOPBACK) != 0) {
      continue;
    }
    char text[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(item->ifa_addr)->sin_addr,
              text, sizeof(text));
    if (IsPrivateIpv4(text)) {
      result.push_back({item->ifa_name, text});
    }
  }
  freeifaddrs(interfaces);
#endif
  return result;
}

std::string HostdPeerService::BestLanAddress() const {
  const auto addresses = LocalInterfaceAddresses();
  if (!addresses.empty()) {
    return addresses.front().second;
  }
  return "127.0.0.1";
}

std::string HostdPeerService::BuildAdvertisedEndpoint() const {
  return "http://" +
         (advertised_address_.empty() ? BestLanAddress()
                                      : advertised_address_) +
         ":" + std::to_string(peer_port_);
}

std::string HostdPeerService::PeerClusterId() const {
  if (!peer_cluster_id_.empty()) {
    return "cluster:" + peer_cluster_id_;
  }
  const std::string fingerprint = TrimCopy(options_.controller_fingerprint.value_or(""));
  if (!fingerprint.empty()) {
    return "fingerprint:" + fingerprint;
  }
  const std::string controller_url = NormalizeControllerUrl(options_.controller_url);
  if (!controller_url.empty()) {
    return "controller:" + controller_url;
  }
  return {};
}

std::string HostdPeerService::BuildBeaconPayload() const {
  json payload{
      {"service", "naim-peer-v1"},
      {"node_name", options_.node_name},
      {"peer_endpoint", BuildAdvertisedEndpoint()},
      {"instance_id", instance_id_},
      {"sent_at", CurrentTimestamp()},
  };
  const std::string cluster_id = PeerClusterId();
  if (!cluster_id.empty()) {
    payload["cluster_id"] = cluster_id;
  }
  const std::string controller_url = NormalizeControllerUrl(options_.controller_url);
  if (!controller_url.empty()) {
    payload["controller_url"] = controller_url;
  }
  const std::string controller_fingerprint = TrimCopy(options_.controller_fingerprint.value_or(""));
  if (!controller_fingerprint.empty()) {
    payload["controller_fingerprint"] = controller_fingerprint;
  }
  return payload.dump();
}

bool HostdPeerService::BeaconMatchesCluster(const json& payload) const {
  const std::string local_cluster_id = PeerClusterId();
  if (local_cluster_id.empty()) {
    return true;
  }
  const std::string remote_cluster_id = payload.value("cluster_id", std::string{});
  if (!remote_cluster_id.empty()) {
    return remote_cluster_id == local_cluster_id;
  }
  const std::string local_fingerprint = TrimCopy(options_.controller_fingerprint.value_or(""));
  if (!local_fingerprint.empty()) {
    return payload.value("controller_fingerprint", std::string{}) == local_fingerprint;
  }
  const std::string local_controller_url = NormalizeControllerUrl(options_.controller_url);
  if (!local_controller_url.empty()) {
    return NormalizeControllerUrl(payload.value("controller_url", std::string{})) ==
           local_controller_url;
  }
  return true;
}

void HostdPeerService::BeaconLoop() {
#if defined(_WIN32)
  return;
#else
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    return;
  }
  int ttl = 1;
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
  if (bind_address_ != "0.0.0.0") {
    sockaddr_in local{};
    local.sin_family = AF_INET;
    inet_pton(AF_INET, bind_address_.c_str(), &local.sin_addr);
    if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
      close(fd);
      return;
    }
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &local.sin_addr,
               sizeof(local.sin_addr));
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(discovery_port_));
  inet_pton(AF_INET, discovery_group_.c_str(), &addr.sin_addr);
  while (!stop_requested_) {
    const std::string payload = BuildBeaconPayload();
    if (discovery_mode_ == "udp-unicast") {
      for (const auto& peer : discovery_peers_) {
        inet_pton(AF_INET, peer.c_str(), &addr.sin_addr);
        sendto(fd, payload.data(), payload.size(), 0,
               reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
      }
    } else {
      sendto(fd, payload.data(), payload.size(), 0,
             reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    }
    for (int i = 0; i < 5 && !stop_requested_; ++i) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }
  close(fd);
#endif
}

void HostdPeerService::ListenLoop() {
#if defined(_WIN32)
  return;
#else
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    return;
  }
  int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  timeval timeout{};
  timeout.tv_sec = 1;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  inet_pton(AF_INET, bind_address_.c_str(), &bind_addr.sin_addr);
  bind_addr.sin_port = htons(static_cast<uint16_t>(discovery_port_));
  if (bind(fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
    close(fd);
    return;
  }
  std::set<std::string> joined;
  auto next_join = std::chrono::steady_clock::now();

  std::array<char, 4096> buffer{};
  while (!stop_requested_) {
    if (discovery_mode_ == "udp-multicast" &&
        std::chrono::steady_clock::now() >= next_join) {
      JoinDiscoveryGroup(fd, &joined);
      next_join = std::chrono::steady_clock::now() + kDiscoveryJoinInterval;
    }
    sockaddr_in remote{};
    socklen_t remote_len = sizeof(remote);
    const ssize_t count = recvfrom(
        fd,
        buffer.data(),
        buffer.size(),
        0,
        reinterpret_cast<sockaddr*>(&remote),
        &remote_len);
    if (count <= 0) {
      if (!stop_requested_) {
        WritePeerState();
      }
      continue;
    }
    const auto parsed = json::parse(
        std::string(buffer.data(), static_cast<std::size_t>(count)),
        nullptr,
        false);
    if (!parsed.is_object()) {
      continue;
    }
    bool invalid = false;
    for (const auto* field :
         {"service", "node_name", "peer_endpoint", "cluster_id",
          "controller_url", "controller_fingerprint", "instance_id"}) {
      if (parsed.contains(field) && !parsed.at(field).is_string())
        invalid = true;
    }
    if (invalid || parsed.value("service", std::string{}) != "naim-peer-v1") {
      continue;
    }
    const std::string peer_node_name = parsed.value("node_name", std::string{});
    if (peer_node_name.empty() || peer_node_name == options_.node_name) {
      continue;
    }
    if (!BeaconMatchesCluster(parsed)) {
      continue;
    }
    char remote_text[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &remote.sin_addr, remote_text, sizeof(remote_text));
    if (discovery_mode_ == "udp-unicast" &&
        std::find(discovery_peers_.begin(), discovery_peers_.end(),
                  remote_text) == discovery_peers_.end()) {
      continue;
    }
    PeerRecord peer;
    peer.peer_node_name = peer_node_name;
    peer.peer_endpoint = parsed.value("peer_endpoint", std::string{});
    if (discovery_mode_ == "udp-unicast") {
      try {
        const auto endpoint = ParseHttpUrl(peer.peer_endpoint);
        if (endpoint.host != remote_text || endpoint.port < 1 ||
            endpoint.port > 65535) {
          continue;
        }
      } catch (const std::exception&) {
        continue;
      }
    }
    peer.cluster_id = parsed.value("cluster_id", std::string{});
    peer.controller_url = parsed.value("controller_url", std::string{});
    peer.controller_fingerprint = parsed.value("controller_fingerprint", std::string{});
    peer.instance_id = parsed.value("instance_id", std::string{});
    peer.remote_address = remote_text;
    peer.local_interface = LocalInterfaceAddresses().empty()
                                ? std::string{}
                                : LocalInterfaceAddresses().front().first;
    peer.seen_udp = true;
    peer.last_seen_at = CurrentTimestamp();
    int rtt_ms = 0;
    peer.tcp_reachable = ProbePeerHealth(peer.peer_endpoint, &rtt_ms);
    peer.rtt_ms = rtt_ms;
    peer.last_probe_at = CurrentTimestamp();
    RecordPeer(std::move(peer));
  }
  close(fd);
#endif
}

void HostdPeerService::JoinDiscoveryGroup(const int fd, std::set<std::string>* joined) const {
#if defined(_WIN32)
  (void)fd;
  (void)joined;
#else
  std::vector<std::string> addresses;
  if (bind_address_ != "0.0.0.0") {
    addresses.push_back(bind_address_);
  } else {
    for (const auto& [_, address] : LocalInterfaceAddresses()) {
      addresses.push_back(address);
    }
    if (addresses.empty()) {
      // No private LAN address: the kernel selects the interface by route.
      addresses.push_back("0.0.0.0");
    }
  }
  for (const auto& address : addresses) {
    if (joined->contains(address)) {
      continue;
    }
    ip_mreq membership{};
    inet_pton(AF_INET, discovery_group_.c_str(), &membership.imr_multiaddr);
    inet_pton(AF_INET, address.c_str(), &membership.imr_interface);
    // EADDRINUSE: a new address of an interface that is already a member.
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership)) == 0 ||
        errno == EADDRINUSE) {
      joined->insert(address);
      std::cerr << "hostd peer discovery joined group=" << discovery_group_
                << " interface=" << address << std::endl;
    }
  }
  // An address that went away can come back on another interface.
  std::erase_if(*joined, [&](const std::string& address) {
    return std::find(addresses.begin(), addresses.end(), address) == addresses.end();
  });
#endif
}

void HostdPeerService::ImageLoop() {
  while (!stop_requested_) {
    if (const auto images = image_exporter_.ListTransferableImages(); images.has_value()) {
      image_catalog_.SetLocalImages(*images);
    }
    AnnounceLocalImages();
    const auto next_scan = std::chrono::steady_clock::now() + kLocalImageScanInterval;
    while (!stop_requested_ && std::chrono::steady_clock::now() < next_scan) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }
}

void HostdPeerService::AnnounceLocalImages() {
  const auto now = std::chrono::steady_clock::now();
  struct Target {
    std::string name;
    std::string endpoint;
    std::uint64_t generation;
  };
  std::vector<Target> targets;
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    for (const auto& [name, peer] : peers_) {
      if (peer.tcp_reachable && !peer.peer_endpoint.empty() &&
          image_catalog_.NeedsAnnouncement(name, now)) {
        targets.push_back({name, peer.peer_endpoint, peer.generation});
      }
    }
  }
  if (targets.empty()) {
    return;
  }
  std::uint64_t version = 0;
  const std::string body = json{
      {"service", "naim-peer-v1"},
      {"node_name", options_.node_name},
      {"instance_id", instance_id_},
      {"images", image_catalog_.LocalImages(&version)},
  }.dump();
  for (const auto& [name, endpoint, generation] : targets) {
    if (stop_requested_) {
      return;
    }
    const bool sent = PostPeerJson(endpoint, "/peer/v1/images/announce", body);
    // Keep network I/O outside the lock. A late reply must not delay an
    // announcement to another peer that now has the same name.
    std::lock_guard<std::mutex> lock(peers_mutex_);
    const auto current = peers_.find(name);
    if (current == peers_.end() || current->second.generation != generation) {
      continue;
    }
    if (sent) {
      image_catalog_.MarkAnnounced(name, version, now);
    } else {
      image_catalog_.MarkFailed(name, now);
    }
  }
}

bool HostdPeerService::PostPeerJson(
    const std::string& endpoint, const std::string& path, const std::string& body) const {
#if defined(_WIN32)
  (void)endpoint;
  (void)path;
  (void)body;
  return false;
#else
  try {
    const auto parsed = ParseHttpUrl(endpoint);
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return false;
    }
    timeval timeout{};
    timeout.tv_sec = 5;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(parsed.port));
    if (inet_pton(AF_INET, parsed.host.c_str(), &addr.sin_addr) != 1 ||
        connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      close(fd);
      return false;
    }
    const std::string request = "POST " + path + " HTTP/1.1\r\nHost: " + parsed.host +
                                "\r\nContent-Type: application/json\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
                                body;
    if (!SendAll(fd, request.data(), request.size())) {
      close(fd);
      return false;
    }
    const auto response = naim::core::ReadBoundedHttpRequest(
        fd,
        naim::core::BoundedHttpReadLimits{
            .max_header_bytes = kMaxPeerHeaderBytes,
            .max_request_bytes = kMaxPeerHealthResponseBytes,
            .idle_timeout = std::chrono::seconds(5),
            .poll_interval_ms = 100,
        },
        ExpectedPeerRequestBytes);
    close(fd);
    return response.status == naim::core::BoundedHttpReadStatus::complete &&
           response.request_data.starts_with("HTTP/1.1 200 ");
  } catch (const std::exception&) {
    return false;
  }
#endif
}

std::string HostdPeerService::HandleImageAnnounce(
    const int client_fd, const std::string& body, int* status_code) {
  const auto request = json::parse(body, nullptr, false);
  if (!request.is_object() || !request.contains("node_name") ||
      !request.at("node_name").is_string() ||
      (request.contains("instance_id") && !request.at("instance_id").is_string()) ||
      !request.contains("images") ||
      !request.at("images").is_array() ||
      request.at("images").size() > HostdPeerImageCatalog::kMaxImagesPerHost) {
    *status_code = 400;
    return json{{"status", "bad_request"}}.dump();
  }
  const std::string node_name = request.at("node_name").get<std::string>();
  std::string remote_text;
#if !defined(_WIN32)
  sockaddr_in remote{};
  socklen_t remote_length = sizeof(remote);
  char text[INET_ADDRSTRLEN] = {};
  if (getpeername(client_fd, reinterpret_cast<sockaddr*>(&remote), &remote_length) == 0 &&
      inet_ntop(AF_INET, &remote.sin_addr, text, sizeof(text)) != nullptr) {
    remote_text = text;
  }
#else
  (void)client_fd;
#endif
  std::vector<std::string> images;
  for (const auto& image : request.at("images")) {
    if (image.is_string()) {
      images.push_back(image.get<std::string>());
    }
  }
  std::size_t recorded = 0;
  {
    // Only a discovered peer of this cluster can announce, from the address
    // of its beacon or of its peer endpoint.
    std::lock_guard<std::mutex> lock(peers_mutex_);
    PrunePeersLocked(std::chrono::steady_clock::now());
    const auto peer = peers_.find(node_name);
    std::string endpoint_host;
    if (peer != peers_.end() && !peer->second.peer_endpoint.empty()) {
      try {
        endpoint_host = ParseHttpUrl(peer->second.peer_endpoint).host;
      } catch (const std::exception&) {
      }
    }
    if (remote_text.empty() || peer == peers_.end() ||
        (request.contains("instance_id") && request.at("instance_id") != peer->second.instance_id) ||
        (peer->second.remote_address != remote_text && endpoint_host != remote_text)) {
      *status_code = 403;
      return json{{"status", "unknown_peer"}}.dump();
    }
    // Check and replace the catalog under the same discovery lock.
    recorded = image_catalog_.SetPeerImages(node_name, std::move(images));
    peer_state_dirty_ = true;
  }
  WritePeerState();
  return json{{"status", "recorded"}, {"images", recorded}}.dump();
}

bool HostdPeerService::ServeImageExport(
    const int client_fd,
    const std::string& body,
    int* status_code,
    std::string* response_body) const {
  const auto request = json::parse(body, nullptr, false);
  const std::string ticket_id =
      request.is_object() ? request.value("ticket_id", std::string{}) : std::string{};
  const std::string image =
      request.is_object() ? request.value("image", std::string{}) : std::string{};
  if (ticket_id.empty() || !naim::PeerImagePolicy::IsTransferable(image)) {
    *status_code = 400;
    *response_body = json{{"status", "bad_request"}}.dump();
    return false;
  }
  if (!ValidateTicketForImage(ticket_id, image)) {
    *status_code = 403;
    *response_body = json{{"status", "forbidden"}}.dump();
    return false;
  }
  if (!image_export_limiter_.TryAcquire()) {
    *status_code = 503;
    *response_body = json{{"status", "busy"}, {"message", "image export limit reached"}}.dump();
    return false;
  }
  const naim::core::ActiveConnectionScope export_scope(&image_export_limiter_);
  const auto content_id = image_exporter_.ContentId(image);
  if (!content_id.has_value()) {
    *status_code = 404;
    *response_body = json{{"status", "not_found"}, {"image", image}}.dump();
    return false;
  }
  const bool signed_archive =
      request.contains("signed_archive") && request.at("signed_archive") == true;
  const std::string signing_key = signed_archive ? ReadPrivateKey() : std::string{};
  if (signed_archive && signing_key.empty()) {
    *status_code = 503;
    *response_body = json{{"status", "signing_key_unavailable"}}.dump();
    return false;
  }
  // Closing the connection ends the stream. Signed clients reserve the final
  // bytes for the signature. Older clients receive the original tar stream.
  const std::string headers =
      "HTTP/1.1 200 OK\r\nContent-Type: application/x-tar\r\nX-Naim-Image-Content: " +
      *content_id + "\r\nConnection: close\r\n\r\n";
  if (SendAll(client_fd, headers.data(), headers.size()) &&
      !image_exporter_.StreamImage(client_fd, image, stop_requested_, ticket_id, *content_id,
                                   signing_key)) {
    std::cerr << "hostd peer image export stopped node=" << options_.node_name
              << " image=" << image << std::endl;
  }
  return true;
}

bool HostdPeerService::ProbePeerHealth(const std::string& endpoint, int* rtt_ms) const {
#if defined(_WIN32)
  (void)endpoint;
  (void)rtt_ms;
  return false;
#else
  try {
    const auto parsed = ParseHttpUrl(endpoint);
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return false;
    }
    timeval timeout{};
    timeout.tv_sec = 2;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(parsed.port));
    if (inet_pton(AF_INET, parsed.host.c_str(), &addr.sin_addr) != 1) {
      close(fd);
      return false;
    }
    const auto start = std::chrono::steady_clock::now();
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      close(fd);
      return false;
    }
    const std::string request =
        "GET /peer/v1/health HTTP/1.1\r\nHost: " + parsed.host +
        "\r\nConnection: close\r\n\r\n";
    if (!SendAll(fd, request.data(), request.size())) {
      close(fd);
      return false;
    }
    const auto response = naim::core::ReadBoundedHttpRequest(
        fd,
        naim::core::BoundedHttpReadLimits{
            .max_header_bytes = kMaxPeerHeaderBytes,
            .max_request_bytes = kMaxPeerHealthResponseBytes,
            .idle_timeout = std::chrono::seconds(2),
            .poll_interval_ms = 100,
        },
        ExpectedPeerRequestBytes);
    close(fd);
    const auto end = std::chrono::steady_clock::now();
    if (rtt_ms != nullptr) {
      *rtt_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count());
    }
    return response.status == naim::core::BoundedHttpReadStatus::complete &&
           response.request_data.find(" 200 ") != std::string::npos &&
           response.request_data.find("\"naim-peer\"") != std::string::npos;
  } catch (const std::exception&) {
    return false;
  }
#endif
}

void HostdPeerService::RecordPeer(PeerRecord peer) {
  const auto now = std::chrono::steady_clock::now();
  peer.last_seen_monotonic = now;
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    PrunePeersLocked(now);
    if (peers_.find(peer.peer_node_name) == peers_.end() &&
        peers_.size() >= max_discovered_peers_) {
      const auto oldest = std::min_element(
          peers_.begin(), peers_.end(), [](const auto& left, const auto& right) {
            return left.second.last_seen_monotonic < right.second.last_seen_monotonic;
          });
      if (oldest != peers_.end()) {
        image_catalog_.ForgetPeer(oldest->first);
        peers_.erase(oldest);
      }
    }
    const auto known = peers_.find(peer.peer_node_name);
    // The same service can send beacons over more than one interface.
    // Without a stable instance and endpoint, require the same address.
    const bool identified = !peer.instance_id.empty() && !peer.peer_endpoint.empty();
    if (known != peers_.end() && known->second.instance_id == peer.instance_id &&
        known->second.peer_endpoint == peer.peer_endpoint &&
        (identified || known->second.remote_address == peer.remote_address)) {
      peer.generation = known->second.generation;
    } else {
      if (known != peers_.end()) image_catalog_.ForgetPeer(peer.peer_node_name);
      peer.generation = ++next_peer_generation_;
    }
    peers_[peer.peer_node_name] = std::move(peer);
    peer_state_dirty_ = true;
  }
  WritePeerState();
}

#if defined(NAIM_HOSTD_PEER_SERVICE_TESTING)
void HostdPeerService::RecordPeerForTesting(const std::string& peer_node_name,
                                            const std::string& remote_address,
                                            const std::string& peer_endpoint,
                                            const std::string& instance_id) {
  PeerRecord peer;
  peer.instance_id = instance_id;
  peer.peer_node_name = peer_node_name;
  peer.remote_address = remote_address;
  peer.peer_endpoint = peer_endpoint;
  peer.tcp_reachable = !peer_endpoint.empty();
  peer.last_seen_at = CurrentTimestamp();
  RecordPeer(std::move(peer));
}

void HostdPeerService::FlushPeerStateForTesting() {
  WritePeerState(true);
}

void HostdPeerService::AuthorizeImageForTesting(const std::string& ticket_id,
                                                const std::string& image) {
  std::lock_guard lock(ticket_mutex_);
  transfer_ticket_cache_[ticket_id] = {{naim::PeerImagePolicy::TicketEntry(image)},
                                       kMaxPeerTransferChunkBytes,
                                       std::time(nullptr) + 60};
}

void HostdPeerService::SetBackendForTesting(std::unique_ptr<HostdBackend> backend) {
  std::lock_guard lock(backend_mutex_);
  cached_backend_ = std::move(backend);
}

void HostdPeerService::ScanLocalImagesForTesting() {
  if (const auto images = image_exporter_.ListTransferableImages(); images.has_value()) {
    image_catalog_.SetLocalImages(*images);
  }
  AnnounceLocalImages();
}
void HostdPeerService::AuthorizeDownloadForTesting(
    const std::string &id, const std::vector<std::string> &paths) {
  std::lock_guard lock(ticket_mutex_);
  transfer_ticket_cache_[id] =
      {paths, kMaxPeerTransferChunkBytes, std::time(nullptr) + 60};
}

void HostdPeerService::AuthorizeUploadForTesting(const std::string &id,
                                                 const std::string &path,
                                                 const std::string &sha,
                                                 std::uintmax_t size,
                                                 const std::string &purpose) {
  std::lock_guard lock(ticket_mutex_);
  CachedUploadTicket ticket;
  ticket.relative_path = path;
  ticket.purpose = purpose;
  ticket.sha256 = sha;
  ticket.size_bytes = size;
  ticket.if_missing = true;
  ticket.max_chunk_bytes = kMaxPeerTransferChunkBytes;
  ticket.expires_at_epoch = std::time(nullptr) + 3600;
  upload_ticket_cache_[id] = std::move(ticket);
}
#endif

void HostdPeerService::PrunePeersLocked(const std::chrono::steady_clock::time_point now) {
  for (auto peer = peers_.begin(); peer != peers_.end();) {
    if (peer->second.last_seen_monotonic.time_since_epoch().count() != 0 &&
        now - peer->second.last_seen_monotonic >= peer_idle_ttl_) {
      image_catalog_.ForgetPeer(peer->first);
      peer = peers_.erase(peer);
      peer_state_dirty_ = true;
    } else {
      ++peer;
    }
  }
}

void HostdPeerService::WritePeerState(const bool force) {
  std::lock_guard<std::mutex> lock(peers_mutex_);
  const auto now = std::chrono::steady_clock::now();
  PrunePeersLocked(now);
  if (!peer_state_dirty_ ||
      (!force && last_peer_state_write_.time_since_epoch().count() != 0 &&
       now - last_peer_state_write_ < kPeerStateWriteInterval)) {
    return;
  }
  json peers = json::array();
  for (const auto& [_, peer] : peers_) {
    peers.push_back(json{
        {"peer_node_name", peer.peer_node_name},
        {"peer_endpoint", peer.peer_endpoint},
        {"cluster_id", peer.cluster_id},
        {"controller_url", peer.controller_url},
        {"controller_fingerprint", peer.controller_fingerprint},
        {"local_interface", peer.local_interface},
        {"remote_address", peer.remote_address},
        {"seen_udp", peer.seen_udp},
        {"tcp_reachable", peer.tcp_reachable},
        {"rtt_ms", peer.rtt_ms},
        {"last_seen_at", peer.last_seen_at},
        {"last_probe_at", peer.last_probe_at},
        {"images", image_catalog_.PeerImages(peer.peer_node_name)},
    });
  }
  std::filesystem::create_directories(options_.state_root);
  const std::filesystem::path target = std::filesystem::path(options_.state_root) / "peer-discovery.json";
  const std::filesystem::path temp = std::filesystem::path(options_.state_root) / "peer-discovery.json.tmp";
  std::ofstream output(temp, std::ios::trunc);
  if (!output.is_open()) {
    throw std::runtime_error("failed to open peer discovery state: " + temp.string());
  }
  output << json{{"peers", peers}, {"updated_at", CurrentTimestamp()}}.dump(2)
         << "\n";
  output.close();
  if (!output) {
    throw std::runtime_error("failed to write peer discovery state: " + temp.string());
  }
  std::filesystem::rename(temp, target);
  peer_state_dirty_ = false;
  last_peer_state_write_ = now;
}

void HostdPeerService::HttpLoop() {
#if defined(_WIN32)
  return;
#else
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return;
  }
  int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  timeval timeout{};
  timeout.tv_sec = 1;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  inet_pton(AF_INET, bind_address_.c_str(), &addr.sin_addr);
  addr.sin_port = htons(static_cast<uint16_t>(peer_port_));
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(fd, 16) != 0) {
    close(fd);
    return;
  }
  while (!stop_requested_) {
    pollfd ready{fd, POLLIN, 0};
    if (poll(&ready, 1, 500) <= 0 || stop_requested_) continue;
    const int client = accept(fd, nullptr, nullptr);
    if (client < 0) {
      continue;
    }
    ApplyHttpClientTimeouts(client);
    if (!connection_limiter_.TryAcquire()) {
      const std::string body = json{{"status", "busy"},
                                    {"message", "peer connection limit reached"}}
                                   .dump();
      const std::string response =
          "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n" +
          std::string("Content-Length: ") + std::to_string(body.size()) +
          "\r\nConnection: close\r\n\r\n" + body;
      SendAll(client, response.data(), response.size());
      close(client);
      continue;
    }
    try {
      std::thread([this, client]() {
        {
          naim::core::ActiveConnectionScope connection_scope(&connection_limiter_);
          HandleHttpClient(client);
        }
        active_connections_cv_.notify_all();
      }).detach();
    } catch (...) {
      connection_limiter_.Release();
      close(client);
      throw;
    }
  }
  close(fd);
#endif
}

void HostdPeerService::HandleHttpClient(int client_fd) {
  int status_code = 200;
  std::string content_type = "application/json";
  std::string response_body;
  std::map<std::string, std::string> response_headers;
  try {
    const auto read_result = naim::core::ReadBoundedHttpRequest(
        client_fd,
        naim::core::BoundedHttpReadLimits{
            .max_header_bytes = kMaxPeerHeaderBytes,
            .max_request_bytes = kMaxPeerHeaderBytes + kMaxPeerTransferChunkBytes,
            .idle_timeout = std::chrono::seconds(30),
            .poll_interval_ms = 250,
        },
        ExpectedPeerRequestBytes);
    if (read_result.status != naim::core::BoundedHttpReadStatus::complete) {
      status_code = naim::core::BoundedHttpReadStatusCode(read_result.status);
      if (status_code == 0) {
        close(client_fd);
        return;
      }
      response_body = json{{"status", "invalid_request"},
                           {"message", read_result.message}}
                          .dump();
    } else {
      const HttpPeerRequest request = ParseHttpPeerRequest(read_result.request_data);
      if (request.method == "GET" && request.path == "/peer/v1/health") {
        response_body = json{
            {"service", "naim-peer"},
            {"node_name", options_.node_name},
            {"peer_endpoint", BuildAdvertisedEndpoint()},
            {"network_config_version", 1},
            {"bind_address", bind_address_},
            {"discovery_mode", discovery_mode_},
        }.dump();
      } else if (request.method == "POST" && request.path == "/peer/v1/images/announce") {
        response_body = HandleImageAnnounce(client_fd, request.body, &status_code);
      } else if (request.method == "POST" && request.path == "/peer/v1/images/export") {
        if (ServeImageExport(client_fd, request.body, &status_code, &response_body)) {
          close(client_fd);
          return;
        }
      } else if (request.method == "POST" && request.path == "/peer/v1/files/manifest") {
        response_body = HandlePeerJsonRequest(
            request.path,
            request.body,
            &status_code,
            &content_type);
      } else if (request.method == "POST" && request.path == "/peer/v1/files/chunk") {
        response_body = HandlePeerChunkRequest(request.body, &status_code, &content_type);
        if (status_code == 200 && content_type == "application/octet-stream") {
          response_headers["X-Naim-Chunk-Sha256"] =
              naim::ComputeSha256Hex(response_body);
        }
      } else if (request.method == "POST" &&
                 request.path == "/peer/v1/files/batch-download") {
        response_body =
            HandlePeerBatchDownload(request.body, &status_code, &content_type);
      } else if (request.method == "POST" &&
                 request.path.starts_with("/peer/v1/files/batch-")) {
        response_body =
            HandlePeerBatchRequest(request, &status_code, &content_type);
      } else if (request.method == "POST" &&
                 request.path == "/peer/v1/files/upload-start") {
        response_body =
            HandlePeerUploadStartRequest(request.body, &status_code, &content_type);
      } else if (request.method == "POST" &&
                 request.path == "/peer/v1/files/upload-chunk") {
        response_body =
            HandlePeerUploadChunkRequest(request, &status_code, &content_type);
      } else if (request.method == "POST" &&
                 request.path == "/peer/v1/files/upload-complete") {
        response_body =
            HandlePeerUploadCompleteRequest(request.body, &status_code, &content_type);
      } else {
        status_code = 404;
        response_body = json{{"status", "not_found"}}.dump();
      }
    }
  } catch (const std::exception& error) {
    status_code = 500;
    response_body = json{{"status", "internal_error"}, {"message", error.what()}}.dump();
    std::cerr << "hostd peer http error"
              << " node=" << options_.node_name
              << " message=" << error.what() << std::endl;
  }
  std::ostringstream response_headers_text;
  response_headers_text << "HTTP/1.1 " << status_code << " " << HttpReason(status_code) << "\r\n";
  response_headers_text << "Content-Type: " << content_type << "\r\n";
  for (const auto& [key, value] : response_headers) {
    response_headers_text << key << ": " << value << "\r\n";
  }
  response_headers_text << "Content-Length: " << response_body.size() << "\r\n";
  response_headers_text << "Connection: close\r\n\r\n";
  const std::string headers = response_headers_text.str();
  SendAll(client_fd, headers.data(), headers.size());
  if (!response_body.empty()) {
    SendAll(client_fd, response_body.data(), response_body.size());
  }
  close(client_fd);
}

HostdPeerService::HttpPeerRequest HostdPeerService::ParseHttpPeerRequest(
    const std::string& request) const {
  HttpPeerRequest parsed;
  const std::size_t first_line_end = request.find("\r\n");
  const std::string first_line =
      first_line_end == std::string::npos ? request : request.substr(0, first_line_end);
  std::istringstream first(first_line);
  first >> parsed.method >> parsed.path;
  const std::size_t query = parsed.path.find('?');
  if (query != std::string::npos) {
    parsed.path = parsed.path.substr(0, query);
  }
  const std::size_t header_end = request.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return parsed;
  }
  std::istringstream headers(request.substr(0, header_end));
  std::string line;
  bool first_header_line = true;
  while (std::getline(headers, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (first_header_line) {
      first_header_line = false;
      continue;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    std::string key = line.substr(0, colon);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) {
      return static_cast<char>(std::tolower(ch));
    });
    std::string value = line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') {
      value.erase(value.begin());
    }
    parsed.headers[key] = value;
  }
  parsed.body = request.substr(header_end + 4);
  return parsed;
}

std::string HostdPeerService::HandlePeerJsonRequest(
    const std::string&,
    const std::string& body,
    int* status_code,
    std::string* content_type) const {
  *content_type = "application/json";
  const auto request = json::parse(body, nullptr, false);
  if (request.is_discarded() || !request.is_object()) {
    *status_code = 400;
    return json{{"status", "bad_request"}}.dump();
  }
  const std::string ticket_id = request.value("ticket_id", std::string{});
  const bool defer_sha256 = request.value("defer_sha256", false);
  std::vector<std::string> source_paths;
  for (const auto& path_value : request.value("source_paths", json::array())) {
    if (!path_value.is_string() || source_paths.size() >= kMaxTicketSourcePaths) {
      *status_code = 400;
      return json{{"status", "bad_request"}}.dump();
    }
    source_paths.push_back(path_value.get<std::string>());
  }
  if (source_paths.empty()) {
    *status_code = 400;
    return json{{"status", "bad_request"}, {"message", "source_paths is empty"}}.dump();
  }
  std::uintmax_t max_chunk_bytes = 0;
  const auto allowed_paths = ValidTicketEntries(ticket_id, &max_chunk_bytes);
  if (!allowed_paths) {
    *status_code = 403;
    return json{{"status", "forbidden"}}.dump();
  }
  const auto path_allowed = [&](const std::string& path) {
    return std::filesystem::path(path).is_absolute() &&
           IsPathUnderStorageRoot(path) && IsPathAllowed(path, *allowed_paths);
  };
  for (const auto& source_path : source_paths) {
    if (!path_allowed(source_path)) {
      *status_code = 403;
      return json{{"status", "forbidden"}}.dump();
    }
  }

  json files = json::array();
  json roots = json::array();
  std::uintmax_t total = 0;
  for (std::size_t root_index = 0; root_index < source_paths.size(); ++root_index) {
    const std::filesystem::path root(source_paths[root_index]);
    const bool is_directory = std::filesystem::is_directory(root);
    roots.push_back(json{
        {"root_index", root_index},
        {"source_path", root.string()},
        {"kind", is_directory ? "directory" : "file"},
    });
    if (is_directory) {
      for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
          continue;
        }
        const auto source_path = entry.path().string();
        if (!path_allowed(source_path)) {
          *status_code = 403;
          return json{{"status", "forbidden"}}.dump();
        }
        const std::string relative =
            std::filesystem::relative(entry.path(), root).generic_string();
        const auto size = std::filesystem::file_size(entry.path());
        total += size;
        files.push_back(json{
            {"root_index", root_index},
            {"source_path", source_path},
            {"relative_path", relative},
            {"size_bytes", size},
            {"sha256",
             defer_sha256 ? std::string{}
                          : naim::ComputeFileSha256Hex(entry.path().string())},
        });
      }
    } else {
      const auto size = std::filesystem::file_size(root);
      total += size;
      files.push_back(json{
          {"root_index", root_index},
          {"source_path", root.string()},
          {"relative_path", root.filename().string()},
          {"size_bytes", size},
          {"sha256",
           defer_sha256 ? std::string{} : naim::ComputeFileSha256Hex(root.string())},
      });
    }
  }
  std::vector<json> file_vector = files.get<std::vector<json>>();
  std::sort(file_vector.begin(), file_vector.end(), [](const json& left, const json& right) {
    const int left_root = left.value("root_index", 0);
    const int right_root = right.value("root_index", 0);
    if (left_root != right_root) {
      return left_root < right_root;
    }
    return left.value("relative_path", std::string{}) <
           right.value("relative_path", std::string{});
  });
  std::string canonical = "naim-model-manifest-v1\n";
  for (const auto& file : file_vector) {
    canonical += "file " + std::to_string(file.value("root_index", 0)) + " " +
                 file.value("relative_path", std::string{}) + " " +
                 std::to_string(file.value("size_bytes", static_cast<std::uintmax_t>(0))) +
                 " " + file.value("sha256", std::string{}) + "\n";
  }
  return json{
      {"status", "manifest-ready"},
      {"phase", "manifest-ready"},
      {"roots", std::move(roots)},
      {"files", std::move(files)},
      {"bytes_total", total},
      {"sha256_deferred", defer_sha256},
      {"manifest_sha256", naim::ComputeSha256Hex(canonical)},
      {"max_chunk_bytes", max_chunk_bytes},
  }.dump();
}

std::string HostdPeerService::HandlePeerChunkRequest(
    const std::string& body,
    int* status_code,
    std::string* content_type) const {
  const auto request = json::parse(body, nullptr, false);
  if (request.is_discarded() || !request.is_object()) {
    *status_code = 400;
    *content_type = "application/json";
    return json{{"status", "bad_request"}}.dump();
  }
  const std::string ticket_id = request.value("ticket_id", std::string{});
  const std::string source_path = request.value("source_path", std::string{});
  std::vector<std::string> allowed_paths;
  std::uintmax_t ticket_max_chunk_bytes = 0;
  if (!ValidateTicketForPath(ticket_id, source_path, &allowed_paths, &ticket_max_chunk_bytes)) {
    *status_code = 403;
    *content_type = "application/json";
    return json{{"status", "forbidden"}}.dump();
  }
  const std::uintmax_t offset =
      request.value("offset", static_cast<std::uintmax_t>(0));
  const std::uintmax_t requested_max =
      request.value("max_bytes", static_cast<std::uintmax_t>(4 * 1024 * 1024));
  const std::uintmax_t max_bytes = std::min(requested_max, ticket_max_chunk_bytes);
  std::ifstream input(source_path, std::ios::binary);
  if (!input.is_open()) {
    *status_code = 404;
    *content_type = "application/json";
    return json{{"status", "not_found"}}.dump();
  }
  input.seekg(0, std::ios::end);
  const std::uintmax_t size = static_cast<std::uintmax_t>(input.tellg());
  if (offset > size) {
    *status_code = 400;
    *content_type = "application/json";
    return json{{"status", "bad_offset"}}.dump();
  }
  input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  std::string bytes;
  bytes.resize(static_cast<std::size_t>(std::min(max_bytes, size - offset)));
  if (!bytes.empty()) {
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(input.gcount()));
  }
  *content_type = "application/octet-stream";
  return bytes;
}

std::string HostdPeerService::HandlePeerUploadStartRequest(
    const std::string& body,
    int* status_code,
    std::string* content_type) const {
  *content_type = "application/json";
  const auto request = json::parse(body, nullptr, false);
  if (request.is_discarded() || !request.is_object()) {
    *status_code = 400;
    return json{{"status", "bad_request"}}.dump();
  }
  const std::string ticket_id = request.value("ticket_id", std::string{});
  std::string relative_path;
  std::string sha256;
  std::uintmax_t size_bytes = 0;
  std::uintmax_t max_chunk_bytes = 0;
  bool if_missing = true;
  if (!ValidateUploadTicket(
          ticket_id,
          &relative_path,
          &sha256,
          &size_bytes,
          &if_missing,
          &max_chunk_bytes, nullptr, nullptr, true)) {
    *status_code = 403;
    return json{{"status", "forbidden"}}.dump();
  }
  const std::filesystem::path target = ResolveUploadTargetPath(relative_path);
  std::lock_guard upload_lock(UploadLock(target));
  if (const auto existing =
          ExistingUpload(target, if_missing, size_bytes, sha256, status_code)) {
    if (existing->at("status") == "already_exists") {
      std::error_code ignored;
      std::filesystem::remove(UploadPartPath(target, sha256), ignored);
    }
    return existing->dump();
  }
  std::error_code error;
  std::filesystem::create_directories(target.parent_path(), error);
  if (error) {
    *status_code = 500;
    return json{{"status", "internal_error"}, {"message", error.message()}}.dump();
  }
  const auto partial = UploadPartPath(target, sha256);
  if (std::filesystem::is_symlink(partial))
    throw std::runtime_error("The partial upload is a symbolic link.");
  const auto retained = std::filesystem::exists(partial)
                            ? std::filesystem::file_size(partial)
                            : 0;
  if (retained > size_bytes)
    throw std::runtime_error("The partial upload exceeds its content version.");
  std::ofstream part(partial, std::ios::binary | std::ios::app);
  if (!part) {
    *status_code = 500;
    return json{{"status", "internal_error"},
                {"message", "Cannot create the file upload."}}
        .dump();
  }
  return json{
      {"status", "ready"},
      {"next_offset", retained},
      {"target_path", target.string()},
      {"target_relative_path", relative_path},
      {"sha256", sha256},
      {"size_bytes", size_bytes},
      {"max_chunk_bytes", max_chunk_bytes},
  }
      .dump();
}

std::string HostdPeerService::HandlePeerUploadChunkRequest(
    const HttpPeerRequest& request,
    int* status_code,
    std::string* content_type) const {
  *content_type = "application/json";
  const auto ticket_it = request.headers.find("x-naim-ticket-id");
  const auto offset_it = request.headers.find("x-naim-offset");
  if (ticket_it == request.headers.end() || offset_it == request.headers.end()) {
    *status_code = 400;
    return json{{"status", "bad_request"}}.dump();
  }
  std::string relative_path;
  std::string sha256;
  std::uintmax_t size_bytes = 0;
  std::uintmax_t max_chunk_bytes = 0;
  bool if_missing = true;
  if (!ValidateUploadTicket(
          ticket_it->second,
          &relative_path,
          &sha256,
          &size_bytes,
          &if_missing,
          &max_chunk_bytes)) {
    *status_code = 403;
    return json{{"status", "forbidden"}}.dump();
  }
  if (request.body.size() > max_chunk_bytes) {
    *status_code = 400;
    return json{{"status", "too_large"}}.dump();
  }
  std::uintmax_t offset = 0;
  try {
    offset = static_cast<std::uintmax_t>(std::stoull(offset_it->second));
  } catch (const std::exception&) {
    *status_code = 400;
    return json{{"status", "bad_request"}, {"message", "invalid upload offset"}}.dump();
  }
  if (offset > size_bytes ||
      static_cast<std::uintmax_t>(request.body.size()) > size_bytes - offset) {
    *status_code = 400;
    return json{{"status", "bad_request"}, {"message", "chunk exceeds ticket size"}}.dump();
  }
  const std::filesystem::path target = ResolveUploadTargetPath(relative_path);
  std::lock_guard upload_lock(UploadLock(target));
  if (if_missing && std::filesystem::exists(target)) {
    return json{{"status", "already_exists"}, {"next_offset", offset}}.dump();
  }
  const std::filesystem::path part = UploadPartPath(target, sha256);
  if (std::filesystem::is_symlink(part))
    throw std::runtime_error("The partial upload is a symbolic link.");
  const auto retained =
      std::filesystem::exists(part) ? std::filesystem::file_size(part) : 0;
  if (offset < retained && request.body.size() <= retained - offset) {
    std::ifstream previous(part, std::ios::binary);
    previous.seekg(offset);
    std::string bytes(request.body.size(), '\0');
    previous.read(bytes.data(), bytes.size());
    if (bytes == request.body)
      return json{{"status", "chunk_written"}, {"next_offset", retained}}
          .dump();
  }
  if (offset != retained) {
    *status_code = 409;
    return json{{"status", "offset_mismatch"}, {"next_offset", retained}}
        .dump();
  }
  std::ofstream output(part, std::ios::binary | std::ios::app);
  output.write(request.body.data(),
               static_cast<std::streamsize>(request.body.size()));
  output.close();
  if (!output)
    throw std::runtime_error("The upload chunk could not be saved.");
  return json{
      {"status", "chunk_written"},
      {"next_offset", offset + request.body.size()},
  }.dump();
}

std::string HostdPeerService::HandlePeerUploadCompleteRequest(
    const std::string& body,
    int* status_code,
    std::string* content_type) const {
  *content_type = "application/json";
  const auto request = json::parse(body, nullptr, false);
  if (request.is_discarded() || !request.is_object()) {
    *status_code = 400;
    return json{{"status", "bad_request"}}.dump();
  }
  const std::string ticket_id = request.value("ticket_id", std::string{});
  std::string relative_path;
  std::string sha256;
  std::uintmax_t size_bytes = 0;
  std::uintmax_t max_chunk_bytes = 0;
  bool if_missing = true;
  if (!ValidateUploadTicket(
          ticket_id,
          &relative_path,
          &sha256,
          &size_bytes,
          &if_missing,
          &max_chunk_bytes, nullptr, nullptr, true)) {
    *status_code = 403;
    return json{{"status", "forbidden"}}.dump();
  }
  const std::filesystem::path target = ResolveUploadTargetPath(relative_path);
  std::lock_guard upload_lock(UploadLock(target));
  if (const auto existing =
          ExistingUpload(target, if_missing, size_bytes, sha256, status_code)) {
    if (existing->at("status") == "already_exists") {
      std::error_code ignored;
      std::filesystem::remove(UploadPartPath(target, sha256), ignored);
    }
    return existing->dump();
  }
  const std::filesystem::path part = UploadPartPath(target, sha256);
  std::error_code error;
  const auto actual_size = std::filesystem::file_size(part, error);
  if (error || actual_size != size_bytes) {
    *status_code = 400;
    return json{{"status", "size_mismatch"}}.dump();
  }
  const std::string actual_sha256 = naim::ComputeFileSha256Hex(part.string());
  std::string expected = sha256;
  std::transform(expected.begin(), expected.end(), expected.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  std::string actual = actual_sha256;
  std::transform(actual.begin(), actual.end(), actual.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  if (actual != expected) {
    *status_code = 400;
    return json{{"status", "sha256_mismatch"}}.dump();
  }
  std::filesystem::rename(part, target, error);
  if (error) {
    *status_code = 500;
    return json{{"status", "internal_error"}, {"message", error.message()}}.dump();
  }
  return json{{"status", "completed"}, {"target_path", target.string()}}.dump();
}

std::string
HostdPeerService::HandlePeerBatchRequest(const HttpPeerRequest &request,
                                         int *status_code,
                                         std::string *content_type) const {
  *content_type = "application/json";
  const bool chunk = request.path == "/peer/v1/files/batch-chunk";
  const auto body = chunk ? json::object() : json::parse(request.body);
  const auto header = request.headers.find("x-naim-ticket-id");
  const auto ticket =
      chunk ? (header == request.headers.end() ? "" : header->second)
            : body.value("ticket_id", std::string{});
  std::string prefix, digest, purpose, sources;
  std::uintmax_t size = 0, max_chunk = 0;
  bool if_missing = true;
  if (!ValidateUploadTicket(ticket, &prefix, &digest, &size, &if_missing,
                            &max_chunk, &purpose, &sources, !chunk) ||
      purpose != "batch-v1") {
    *status_code = 403;
    return json{{"status", "forbidden"}}.dump();
  }
  try {
    naim::storage::FileBatchStore store(options_.storage_root);
    if (request.path == "/peer/v1/files/batch-start") {
      const auto &manifest = body.at("manifest");
      const auto bytes = manifest.dump();
      if (bytes.size() != size || naim::ComputeSha256Hex(bytes) != digest ||
          prefix != "training/artifacts") {
        *status_code = 403;
        return json{{"status", "manifest_not_authorized"}}.dump();
      }
      naim::storage::ValidateBatchManifest(manifest);
      for (const auto &file : manifest.at("files"))
        if (!naim::storage::IsArtifactUpload(file.at("relative_path").get<std::string>(),
                                              file.at("sha256").get<std::string>())) {
          *status_code = 403;
          return json{{"status", "path_not_authorized"}}.dump();
        }
      auto hints = json::array();
      const auto root = std::filesystem::canonical(options_.storage_root);
      for (auto source : json::parse(sources)) {
        const auto path =
            std::filesystem::path(source.at("source_path").get<std::string>());
        const auto relative = path.lexically_relative(root);
        if (relative.empty() || relative == "." || relative.is_absolute() ||
            std::any_of(relative.begin(), relative.end(),
                        [](const auto &part) { return part == ".."; }))
          continue;
        source["relative_root"] = relative.generic_string();
        hints.push_back(std::move(source));
      }
      auto result = store.Prepare(manifest, hints);
      result["chunk_encoding"] = "zstd";
      return result.dump();
    }
    if (chunk) {
      const auto offset_header = request.headers.find("x-naim-offset");
      if (offset_header == request.headers.end())
        throw std::runtime_error("The batch chunk has no offset.");
      std::size_t end = 0;
      const auto offset = std::stoull(offset_header->second, &end);
      if (end != offset_header->second.size())
        throw std::runtime_error("The batch offset is invalid.");
      const auto encoding = request.headers.find("x-naim-chunk-encoding");
      if (encoding != request.headers.end()) {
        if (encoding->second != "zstd")
          throw std::runtime_error("Unsupported batch chunk encoding.");
        return store.Write(digest, offset, ExpandBatchChunk(request.body)).dump();
      }
      return store.Write(digest, offset, request.body).dump();
    }
    if (request.path == "/peer/v1/files/batch-complete")
      return store.Complete(digest).dump();
    if (request.path == "/peer/v1/files/batch-cancel") {
      store.Cancel(digest);
      return json{{"status", "cancelled"}}.dump();
    }
    *status_code = 404;
    return json{{"status", "not_found"}}.dump();
  } catch (const std::exception &error) {
    *status_code = 409;
    return json{{"status", "batch_not_committed"}, {"message", error.what()}}
        .dump();
  }
}

std::string
HostdPeerService::HandlePeerBatchDownload(const std::string &body,
                                          int *status_code,
                                          std::string *content_type) const {
  *content_type = "application/json";
  const auto request = json::parse(body);
  const auto &files = request.at("files");
  if (!files.is_array() || files.empty() || files.size() > naim::storage::kDownloadFileLimit) {
    *status_code = 400;
    return json{{"status", "invalid_batch"}}.dump();
  }
  const auto allowed_paths =
      ValidTicketEntries(request.at("ticket_id"), nullptr);
  if (!allowed_paths) {
    *status_code = 403;
    return json{{"status", "forbidden"}}.dump();
  }
  std::vector<naim::storage::BatchFile> selected;
  std::uintmax_t bytes = 0;
  for (const auto &file : files) {
    const auto path = file.at("source_path").get<std::string>();
    if (!std::filesystem::path(path).is_absolute() ||
        !IsPathUnderStorageRoot(path) || !IsPathAllowed(path, *allowed_paths)) {
      *status_code = 403;
      return json{{"status", "forbidden"}}.dump();
    }
    const auto size = file.at("size_bytes").get<std::uintmax_t>();
    if (size > naim::storage::kDownloadPayloadLimit - bytes) {
      *status_code = 400;
      return json{{"status", "batch_too_large"}}.dump();
    }
    bytes += size;
    selected.push_back(
        {path, std::to_string(selected.size()), file.at("sha256"), size});
  }
  auto body_bytes = naim::storage::PackDownloadBatch(selected);
  *content_type = "application/x-tar";
  return body_bytes;
}

std::string HostdPeerService::ReadPrivateKey() const {
  std::ifstream input(options_.host_private_key.value_or(""));
  std::string value;
  std::getline(input, value);
  return value;
}

std::optional<std::vector<std::string>> HostdPeerService::ValidTicketEntries(
    const std::string& ticket_id,
    std::uintmax_t* max_chunk_bytes) const {
  if (ticket_id.empty()) {
    return std::nullopt;
  }
  std::unique_lock lock(ticket_mutex_);
  const auto now = std::time(nullptr);
  PruneTransferTicketsLocked(now);
  const auto cached = transfer_ticket_cache_.find(ticket_id);
  if (cached != transfer_ticket_cache_.end() && cached->second.expires_at_epoch > now &&
      cached->second.refresh_at > std::chrono::steady_clock::now()) {
    if (max_chunk_bytes != nullptr) {
      *max_chunk_bytes = cached->second.max_chunk_bytes == 0
                             ? kMaxPeerTransferChunkBytes
                             : cached->second.max_chunk_bytes;
    }
    return cached->second.source_paths;
  }
  if (cached != transfer_ticket_cache_.end()) {
    transfer_ticket_cache_.erase(cached);
  }
  lock.unlock();
  std::lock_guard backend_lock(backend_mutex_);
  const auto started = std::chrono::steady_clock::now();
  static LauncherHostdBackendSupport support;
  if (!cached_backend_) {
    cached_backend_ = std::make_unique<naim::hostd::HttpHostdBackend>(
        options_.controller_url,
        ReadPrivateKey(),
        options_.controller_fingerprint.value_or(""),
        options_.onboarding_key.value_or(""),
        options_.onboarding_key_file.value_or(""),
        options_.node_name,
        options_.storage_root,
        support);
  }
  json response;
  try {
    response = cached_backend_->ValidateFileTransferTicket(options_.node_name, ticket_id);
  } catch (const std::exception&) {
    cached_backend_.reset();
    throw;
  }
  if (response.value("status", std::string{}) != "valid") {
    return std::nullopt;
  }
  std::vector<std::string> paths;
  std::size_t path_bytes = 0;
  for (const auto& path_value : response.value("source_paths", json::array())) {
    if (path_value.is_string()) {
      std::string path = path_value.get<std::string>();
      if (path.size() > kMaxTicketSourcePathBytes - path_bytes ||
          paths.size() >= kMaxTicketSourcePaths) {
        return std::nullopt;
      }
      path_bytes += path.size();
      paths.push_back(std::move(path));
    }
  }
  std::uintmax_t resolved_max_chunk_bytes =
      response.value("max_chunk_bytes", static_cast<std::uintmax_t>(0));
  if (resolved_max_chunk_bytes == 0) {
    resolved_max_chunk_bytes = kMaxPeerTransferChunkBytes;
  }
  resolved_max_chunk_bytes =
      std::min<std::uintmax_t>(resolved_max_chunk_bytes, kMaxPeerTransferChunkBytes);
  std::time_t expires_at_epoch = ParseSqlTimestampUtc(response.value("expires_at", std::string{}));
  if (expires_at_epoch <= std::time(nullptr)) return std::nullopt;
  const bool worker = response.value("requester_kind", "") != "controller" &&
                      !(paths.size() == 1 && paths.front().starts_with("naim-image:"));
  const auto refresh_at = worker
      ? started + std::chrono::seconds(std::clamp(response.value("cache_seconds", 0), 0, 2))
      : std::chrono::steady_clock::time_point::max();
  if (max_chunk_bytes) *max_chunk_bytes = resolved_max_chunk_bytes;
  if (refresh_at <= std::chrono::steady_clock::now()) return paths;
  lock.lock();
  if (transfer_ticket_cache_.size() >= max_transfer_tickets_) {
    const auto earliest = std::min_element(
        transfer_ticket_cache_.begin(),
        transfer_ticket_cache_.end(),
        [](const auto& left, const auto& right) {
          return left.second.expires_at_epoch < right.second.expires_at_epoch;
        });
    if (earliest != transfer_ticket_cache_.end()) {
      transfer_ticket_cache_.erase(earliest);
    }
  }
  transfer_ticket_cache_[ticket_id] = CachedTransferTicket{
      paths,
      resolved_max_chunk_bytes,
      expires_at_epoch,
      refresh_at,
  };
  return paths;
}

bool HostdPeerService::ValidateTicketForImage(
    const std::string& ticket_id, const std::string& image) const {
  const auto entries = ValidTicketEntries(ticket_id, nullptr);
  return entries.has_value() &&
         std::find(entries->begin(), entries->end(),
                   naim::PeerImagePolicy::TicketEntry(image)) != entries->end();
}

bool HostdPeerService::ValidateTicketForPath(
    const std::string& ticket_id,
    const std::string& source_path,
    std::vector<std::string>* allowed_paths,
    std::uintmax_t* max_chunk_bytes) const {
  if (!std::filesystem::path(source_path).is_absolute() ||
      !IsPathUnderStorageRoot(source_path)) {
    return false;
  }
  std::uintmax_t resolved_max_chunk_bytes = 0;
  const auto paths = ValidTicketEntries(ticket_id, &resolved_max_chunk_bytes);
  if (!paths.has_value() || !IsPathAllowed(source_path, *paths)) {
    return false;
  }
  if (allowed_paths != nullptr) {
    *allowed_paths = *paths;
  }
  if (max_chunk_bytes != nullptr) {
    *max_chunk_bytes = resolved_max_chunk_bytes;
  }
  return true;
}

void HostdPeerService::PruneTransferTicketsLocked(const std::time_t now) const {
  if (now < next_ticket_prune_)
    return;
  next_ticket_prune_ = now + 1;
  for (auto ticket = upload_ticket_cache_.begin(); ticket != upload_ticket_cache_.end();) {
    if (ticket->second.expires_at_epoch <= now) ticket = upload_ticket_cache_.erase(ticket);
    else ++ticket;
  }
  for (auto ticket = transfer_ticket_cache_.begin();
       ticket != transfer_ticket_cache_.end();) {
    if (ticket->second.expires_at_epoch <= now) {
      ticket = transfer_ticket_cache_.erase(ticket);
    } else {
      ++ticket;
    }
  }
}

bool HostdPeerService::IsPathAllowed(
    const std::string& source_path,
    const std::vector<std::string>& allowed_paths) const {
  const auto source = std::filesystem::weakly_canonical(source_path);
  // Exact file grants need no filesystem lookup of the other ticket paths.
  // ValidateTicketForPath checks storage containment before reaching here.
  if (std::find(allowed_paths.begin(), allowed_paths.end(), source_path) !=
      allowed_paths.end()) {
    return true;
  }
  for (const auto& allowed_path : allowed_paths) {
    // Image entries (PeerImagePolicy::TicketEntry) are not paths.
    if (!std::filesystem::path(allowed_path).is_absolute()) {
      continue;
    }
    const auto allowed = std::filesystem::weakly_canonical(allowed_path);
    if (source == allowed) {
      return true;
    }
    if (std::filesystem::is_directory(allowed)) {
      const std::string source_text = source.string();
      std::string allowed_text = allowed.string();
      if (!allowed_text.empty() && allowed_text.back() != '/') {
        allowed_text.push_back('/');
      }
      if (source_text.rfind(allowed_text, 0) == 0) {
        return true;
      }
    }
  }
  return false;
}

bool HostdPeerService::IsPathUnderStorageRoot(const std::string& source_path) const {
  if (options_.storage_root.empty()) {
    return false;
  }
  std::error_code error;
  const auto storage = std::filesystem::weakly_canonical(options_.storage_root, error);
  if (error) {
    return false;
  }
  const auto source = std::filesystem::weakly_canonical(source_path, error);
  if (error) {
    return false;
  }
  std::string storage_text = storage.string();
  std::string source_text = source.string();
  if (!storage_text.empty() && storage_text.back() != '/') {
    storage_text.push_back('/');
  }
  return source == storage || source_text.rfind(storage_text, 0) == 0;
}

bool HostdPeerService::ValidateUploadTicket(
    const std::string &ticket_id, std::string *target_relative_path,
    std::string *sha256, std::uintmax_t *size_bytes, bool *if_missing,
    std::uintmax_t *max_chunk_bytes, std::string *purpose,
    std::string *reuse_manifests, bool refresh) const {
  if (ticket_id.empty() || options_.storage_root.empty()) return false;
  std::unique_lock lock(ticket_mutex_);
  const auto now = std::time(nullptr);
  PruneTransferTicketsLocked(now);
  const auto assign = [&](const CachedUploadTicket &ticket) {
    if (!purpose && ticket.purpose != "file")
      return false;
    if (purpose)
      *purpose = ticket.purpose;
    if (reuse_manifests)
      *reuse_manifests = ticket.reuse_manifests;
    if (target_relative_path)
      *target_relative_path = ticket.relative_path;
    if (sha256)
      *sha256 = ticket.sha256;
    if (size_bytes)
      *size_bytes = ticket.size_bytes;
    if (if_missing)
      *if_missing = ticket.if_missing;
    if (max_chunk_bytes)
      *max_chunk_bytes = ticket.max_chunk_bytes;
    return true;
  };
  if (const auto found = upload_ticket_cache_.find(ticket_id); found != upload_ticket_cache_.end()) {
    const auto& cached = found->second;
    if (cached.expires_at_epoch > now && cached.refresh_at > std::chrono::steady_clock::now() &&
        (!refresh || cached.refresh_at == std::chrono::steady_clock::time_point::max()))
      return assign(cached);
    upload_ticket_cache_.erase(found);
  }
  lock.unlock();
  std::lock_guard backend_lock(backend_mutex_);
  const auto started = std::chrono::steady_clock::now();
  static LauncherHostdBackendSupport support;
  if (!cached_backend_) cached_backend_ = std::make_unique<naim::hostd::HttpHostdBackend>(
      options_.controller_url, ReadPrivateKey(),
      options_.controller_fingerprint.value_or(""),
      options_.onboarding_key.value_or(""), options_.onboarding_key_file.value_or(""), options_.node_name,
      options_.storage_root, support);
  json response;
  try {
    response = cached_backend_->ValidateFileUploadTicket(options_.node_name, ticket_id);
  } catch (const std::exception&) {
    cached_backend_.reset();
    throw;
  }
  if (response.value("status", std::string{}) != "valid") return false;
  CachedUploadTicket ticket;
  ticket.purpose = response.value("purpose", std::string("file"));
  ticket.reuse_manifests =
      response.value("reuse_manifests", json::array()).dump();
  ticket.relative_path = std::filesystem::path(response.value("target_relative_path", std::string{}))
      .lexically_normal().generic_string();
  if (ticket.relative_path.empty() || ticket.relative_path == "." || ticket.relative_path.front() == '/' ||
      ticket.relative_path == ".." || ticket.relative_path.rfind("../", 0) == 0 ||
      ticket.relative_path.size() > kMaxTicketSourcePathBytes) return false;
  ticket.sha256 = response.value("sha256", std::string{});
  if (!response.contains("size_bytes") ||
      !response.at("size_bytes").is_number_integer() ||
      response.at("size_bytes") < 0)
    return false;
  ticket.size_bytes = response.at("size_bytes").get<std::uintmax_t>();
  ticket.if_missing = response.value("if_missing", true);
  ticket.max_chunk_bytes = response.value("max_chunk_bytes", kMaxPeerTransferChunkBytes);
  if (!ticket.max_chunk_bytes) ticket.max_chunk_bytes = kMaxPeerTransferChunkBytes;
  ticket.max_chunk_bytes = std::min<std::uintmax_t>(ticket.max_chunk_bytes, kMaxPeerTransferChunkBytes);
  ticket.expires_at_epoch = ParseSqlTimestampUtc(response.value("expires_at", std::string{}));
  if (ticket.expires_at_epoch <= std::time(nullptr) || ticket.sha256.empty())
    return false;
  // Only chunk writes can reuse a decision. Start and commit check the live attempt.
  ticket.refresh_at = started +
      std::chrono::seconds(std::clamp(response.value("cache_seconds", 0), 0, 2));
  if (!assign(ticket)) return false;
  if (ticket.refresh_at > std::chrono::steady_clock::now()) {
    ticket.reuse_manifests.clear();
    lock.lock();
    if (upload_ticket_cache_.size() >= max_transfer_tickets_)
      upload_ticket_cache_.erase(upload_ticket_cache_.begin());
    upload_ticket_cache_[ticket_id] = std::move(ticket);
  }
  return true;
}

std::filesystem::path HostdPeerService::ResolveUploadTargetPath(
    const std::string& relative_path) const {
  std::error_code error;
  const auto storage = std::filesystem::weakly_canonical(options_.storage_root, error);
  if (error) {
    throw std::runtime_error("storage root is not canonicalizable: " + error.message());
  }
  const auto lexical_target = (storage / relative_path).lexically_normal();
  const auto target_parent =
      std::filesystem::weakly_canonical(lexical_target.parent_path(), error);
  if (error) {
    throw std::runtime_error("upload target parent is not canonicalizable: " + error.message());
  }
  const auto target = target_parent / lexical_target.filename();
  const std::string storage_text = storage.string() + "/";
  const std::string parent_text = target_parent.string();
  if (target_parent != storage && parent_text.rfind(storage_text, 0) != 0) {
    throw std::runtime_error("upload target escapes storage root");
  }
  return target;
}

}  // namespace naim::hostd
