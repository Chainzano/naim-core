#include "naim/host/app/hostd_desired_state_apply_support.h"

#include "naim/host/app/hostd_mount_roots.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "naim/core/platform_compat.h"
#include "naim/host/app/hostd_desired_state_display_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_model_device_admission.h"
#include "naim/host/app/hostd_runtime_telemetry_support.h"
#include "naim/planning/compose_renderer.h"
#include "naim/planning/planner.h"
#include "naim/runtime/infer_runtime_config.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/plane_field_checks.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

namespace {

constexpr auto kRuntimeReadyTimeout = std::chrono::seconds(600);

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open live file for adoption: " + path.string());
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

std::string TrimTrailingWhitespace(std::string value) {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0) {
    value.pop_back();
  }
  return value;
}

void RequireEquivalentJsonFile(
    const std::filesystem::path& path,
    const std::string& expected,
    const std::string& label) {
  const auto live_json = nlohmann::json::parse(ReadTextFile(path));
  const auto expected_json = nlohmann::json::parse(expected);
  if (live_json != expected_json) {
    throw std::runtime_error(
        "cannot adopt live state: " + label + " differs from desired at " + path.string());
  }
}

void RequireEquivalentTextFile(
    const std::filesystem::path& path,
    const std::string& expected,
    const std::string& label) {
  if (TrimTrailingWhitespace(ReadTextFile(path)) != TrimTrailingWhitespace(expected)) {
    throw std::runtime_error(
        "cannot adopt live state: " + label + " differs from desired at " + path.string());
  }
}

constexpr std::uintmax_t kAppModelChunkBytes = 512ULL * 1024ULL;
constexpr std::uintmax_t kAppModelPeerChunkBytes = 64ULL * 1024ULL * 1024ULL;
constexpr int kAppModelPollAttempts = 600;
constexpr std::chrono::milliseconds kAppModelPollInterval(500);
constexpr int kPeerHttpTimeoutSeconds = 30;
constexpr int kPeerHttpAttempts = 3;

struct PeerHttpResponse {
  int status_code = 0;
  std::map<std::string, std::string> headers;
  std::string body;
};

struct PeerChunkStreamResult {
  std::uintmax_t bytes_written = 0;
};

struct PeerEndpoint {
  std::string raw;
  std::string host;
  int port = 29999;
};

std::string Lowercase(std::string value);

PeerEndpoint ParsePeerEndpoint(std::string endpoint) {
  PeerEndpoint parsed;
  parsed.raw = endpoint;
  if (endpoint.rfind("http://", 0) == 0) {
    endpoint = endpoint.substr(7);
  }
  const std::size_t slash = endpoint.find('/');
  if (slash != std::string::npos) {
    endpoint = endpoint.substr(0, slash);
  }
  const std::size_t colon = endpoint.rfind(':');
  if (colon == std::string::npos) {
    parsed.host = endpoint;
  } else {
    parsed.host = endpoint.substr(0, colon);
    parsed.port = std::stoi(endpoint.substr(colon + 1));
  }
  if (parsed.host.empty()) {
    throw std::runtime_error("invalid peer endpoint: " + parsed.raw);
  }
  return parsed;
}

void ApplyPeerSocketTimeouts(naim::platform::SocketHandle fd) {
  const int receive_buffer_bytes = 16 * 1024 * 1024;
  const int send_buffer_bytes = 1024 * 1024;
  setsockopt(
      fd,
      SOL_SOCKET,
      SO_RCVBUF,
      reinterpret_cast<const char*>(&receive_buffer_bytes),
      sizeof(receive_buffer_bytes));
  setsockopt(
      fd,
      SOL_SOCKET,
      SO_SNDBUF,
      reinterpret_cast<const char*>(&send_buffer_bytes),
      sizeof(send_buffer_bytes));
#if defined(_WIN32)
  const DWORD timeout_ms = kPeerHttpTimeoutSeconds * 1000;
  setsockopt(
      fd,
      SOL_SOCKET,
      SO_RCVTIMEO,
      reinterpret_cast<const char*>(&timeout_ms),
      sizeof(timeout_ms));
  setsockopt(
      fd,
      SOL_SOCKET,
      SO_SNDTIMEO,
      reinterpret_cast<const char*>(&timeout_ms),
      sizeof(timeout_ms));
#else
  timeval timeout{};
  timeout.tv_sec = kPeerHttpTimeoutSeconds;
  timeout.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
}

std::string Sha256DigestHex(const std::array<unsigned char, crypto_hash_sha256_BYTES>& digest) {
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (unsigned char byte : digest) {
    out << std::setw(2) << static_cast<int>(byte);
  }
  return out.str();
}

std::map<std::string, std::string> ParsePeerHeaders(const std::string& headers) {
  std::map<std::string, std::string> parsed;
  std::istringstream header_lines(headers);
  std::string header_line;
  bool first_header = true;
  while (std::getline(header_lines, header_line)) {
    if (!header_line.empty() && header_line.back() == '\r') {
      header_line.pop_back();
    }
    if (first_header) {
      first_header = false;
      continue;
    }
    const std::size_t colon = header_line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    std::string key = header_line.substr(0, colon);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) {
      return static_cast<char>(std::tolower(ch));
    });
    std::string value = header_line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') {
      value.erase(value.begin());
    }
    parsed[key] = value;
  }
  return parsed;
}

std::optional<std::uintmax_t> ParseContentLength(
    const std::map<std::string, std::string>& headers) {
  const auto it = headers.find("content-length");
  if (it == headers.end()) {
    return std::nullopt;
  }
  try {
    return static_cast<std::uintmax_t>(std::stoull(it->second));
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

naim::platform::SocketHandle ConnectPeerSocket(const PeerEndpoint& target) {
  naim::platform::EnsureSocketsInitialized();
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* results = nullptr;
  const std::string port_text = std::to_string(target.port);
  const int lookup = getaddrinfo(target.host.c_str(), port_text.c_str(), &hints, &results);
  if (lookup != 0) {
    throw std::runtime_error("failed to resolve peer endpoint: " + target.raw);
  }
  naim::platform::SocketHandle fd = naim::platform::kInvalidSocket;
  for (addrinfo* candidate = results; candidate != nullptr; candidate = candidate->ai_next) {
    fd = socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (!naim::platform::IsSocketValid(fd)) {
      continue;
    }
    ApplyPeerSocketTimeouts(fd);
    if (connect(fd, candidate->ai_addr, static_cast<socklen_t>(candidate->ai_addrlen)) == 0) {
      break;
    }
    naim::platform::CloseSocket(fd);
    fd = naim::platform::kInvalidSocket;
  }
  freeaddrinfo(results);
  if (!naim::platform::IsSocketValid(fd)) {
    throw std::runtime_error("failed to connect to peer endpoint: " + target.raw);
  }
  return fd;
}

void SendPeerRequestBytes(naim::platform::SocketHandle fd, const std::string& request_text) {
  const char* data = request_text.data();
  std::size_t remaining = request_text.size();
  while (remaining > 0) {
    const ssize_t written = naim::platform::SendSocket(fd, data, remaining, 0);
    if (written <= 0) {
      throw std::runtime_error(
          "failed to write peer request: " + naim::platform::LastSocketErrorMessage());
    }
    data += written;
    remaining -= static_cast<std::size_t>(written);
  }
}

std::string BuildPeerPostRequest(
    const PeerEndpoint& target,
    const std::string& path,
    const std::string& body,
    const std::string& content_type) {
  std::ostringstream request;
  request << "POST " << path << " HTTP/1.1\r\n";
  request << "Host: " << target.host << ":" << target.port << "\r\n";
  request << "Connection: close\r\n";
  request << "Content-Type: " << content_type << "\r\n";
  request << "Content-Length: " << body.size() << "\r\n\r\n";
  request << body;
  return request.str();
}

PeerChunkStreamResult StreamPeerChunkToOutput(
    const std::string& endpoint,
    const nlohmann::json& payload,
    std::ostream& output) {
  naim::InitializeCrypto();
  const PeerEndpoint target = ParsePeerEndpoint(endpoint);
  naim::platform::SocketHandle fd = ConnectPeerSocket(target);
  try {
    SendPeerRequestBytes(
        fd,
        BuildPeerPostRequest(
            target,
            "/peer/v1/files/chunk",
            payload.dump(),
            "application/json"));

    std::vector<char> buffer(1024 * 1024);
    std::string response_prefix;
    std::size_t headers_end = std::string::npos;
    while (headers_end == std::string::npos) {
      const ssize_t read_count = naim::platform::ReceiveSocket(fd, buffer.data(), buffer.size(), 0);
      if (read_count < 0) {
        throw std::runtime_error(
            "failed to read peer response: " + naim::platform::LastSocketErrorMessage());
      }
      if (read_count == 0) {
        throw std::runtime_error("peer chunk response ended before headers");
      }
      response_prefix.append(buffer.data(), static_cast<std::size_t>(read_count));
      headers_end = response_prefix.find("\r\n\r\n");
    }

    const std::string header_text = response_prefix.substr(0, headers_end);
    std::istringstream status(header_text.substr(0, header_text.find("\r\n")));
    std::string version;
    int status_code = 0;
    status >> version >> status_code;
    const std::map<std::string, std::string> headers = ParsePeerHeaders(header_text);
    const std::string initial_body = response_prefix.substr(headers_end + 4);
    if (status_code >= 400) {
      std::string detail = initial_body.substr(0, 512);
      naim::platform::CloseSocket(fd);
      throw std::runtime_error(
          "peer request failed with status " + std::to_string(status_code) +
          (detail.empty() ? std::string{} : ": " + detail));
    }

    crypto_hash_sha256_state context;
    crypto_hash_sha256_init(&context);
    std::uintmax_t bytes_written = 0;
    const std::optional<std::uintmax_t> content_length = ParseContentLength(headers);

    auto consume_body = [&](const char* data, std::size_t size) {
      if (size == 0) {
        return;
      }
      crypto_hash_sha256_update(
          &context,
          reinterpret_cast<const unsigned char*>(data),
          static_cast<unsigned long long>(size));
      output.write(data, static_cast<std::streamsize>(size));
      if (!output.good()) {
        throw std::runtime_error("failed to write peer chunk to output");
      }
      bytes_written += size;
    };

    if (!initial_body.empty()) {
      const std::size_t allowed =
          content_length ? static_cast<std::size_t>(
                               std::min<std::uintmax_t>(*content_length, initial_body.size()))
                         : initial_body.size();
      consume_body(initial_body.data(), allowed);
    }
    while (!content_length || bytes_written < *content_length) {
      const ssize_t read_count = naim::platform::ReceiveSocket(fd, buffer.data(), buffer.size(), 0);
      if (read_count < 0) {
        throw std::runtime_error(
            "failed to read peer response: " + naim::platform::LastSocketErrorMessage());
      }
      if (read_count == 0) {
        break;
      }
      std::size_t body_size = static_cast<std::size_t>(read_count);
      if (content_length && bytes_written + body_size > *content_length) {
        body_size = static_cast<std::size_t>(*content_length - bytes_written);
      }
      consume_body(buffer.data(), body_size);
    }
    if (content_length && bytes_written != *content_length) {
      throw std::runtime_error("peer chunk response ended before content-length was satisfied");
    }

    const auto chunk_sha256_it = headers.find("x-naim-chunk-sha256");
    if (chunk_sha256_it != headers.end()) {
      std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
      crypto_hash_sha256_final(&context, digest.data());
      if (Lowercase(Sha256DigestHex(digest)) != Lowercase(chunk_sha256_it->second)) {
        throw std::runtime_error("direct app model transfer chunk checksum mismatch");
      }
    }
    naim::platform::CloseSocket(fd);
    return PeerChunkStreamResult{bytes_written};
  } catch (...) {
    naim::platform::CloseSocket(fd);
    throw;
  }
}

PeerHttpResponse SendPeerHttpRawRequest(
    const std::string& endpoint,
    const std::string& path,
    const std::string& body,
    const std::string& content_type) {
  const PeerEndpoint target = ParsePeerEndpoint(endpoint);
  naim::platform::EnsureSocketsInitialized();
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* results = nullptr;
  const std::string port_text = std::to_string(target.port);
  const int lookup = getaddrinfo(target.host.c_str(), port_text.c_str(), &hints, &results);
  if (lookup != 0) {
    throw std::runtime_error("failed to resolve peer endpoint: " + target.raw);
  }
  naim::platform::SocketHandle fd = naim::platform::kInvalidSocket;
  for (addrinfo* candidate = results; candidate != nullptr; candidate = candidate->ai_next) {
    fd = socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (!naim::platform::IsSocketValid(fd)) {
      continue;
    }
    ApplyPeerSocketTimeouts(fd);
    if (connect(fd, candidate->ai_addr, static_cast<socklen_t>(candidate->ai_addrlen)) == 0) {
      break;
    }
    naim::platform::CloseSocket(fd);
    fd = naim::platform::kInvalidSocket;
  }
  freeaddrinfo(results);
  if (!naim::platform::IsSocketValid(fd)) {
    throw std::runtime_error("failed to connect to peer endpoint: " + target.raw);
  }
  std::ostringstream request;
  request << "POST " << path << " HTTP/1.1\r\n";
  request << "Host: " << target.host << ":" << target.port << "\r\n";
  request << "Connection: close\r\n";
  request << "Content-Type: " << content_type << "\r\n";
  request << "Content-Length: " << body.size() << "\r\n\r\n";
  request << body;
  const std::string request_text = request.str();
  const char* data = request_text.data();
  std::size_t remaining = request_text.size();
  while (remaining > 0) {
    const ssize_t written = naim::platform::SendSocket(fd, data, remaining, 0);
    if (written <= 0) {
      const std::string error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(fd);
      throw std::runtime_error("failed to write peer request: " + error);
    }
    data += written;
    remaining -= static_cast<std::size_t>(written);
  }
  std::string response_text;
  std::vector<char> buffer(1024 * 1024);
  bool reserved_body = false;
  while (true) {
    const ssize_t read_count = naim::platform::ReceiveSocket(fd, buffer.data(), buffer.size(), 0);
    if (read_count < 0) {
      const std::string error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(fd);
      throw std::runtime_error("failed to read peer response: " + error);
    }
    if (read_count == 0) {
      break;
    }
    response_text.append(buffer.data(), static_cast<std::size_t>(read_count));
    if (!reserved_body) {
      const std::size_t headers_end = response_text.find("\r\n\r\n");
      if (headers_end != std::string::npos) {
        const std::string headers = response_text.substr(0, headers_end);
        std::istringstream header_lines(headers);
        std::string header_line;
        while (std::getline(header_lines, header_line)) {
          if (!header_line.empty() && header_line.back() == '\r') {
            header_line.pop_back();
          }
          const std::size_t colon = header_line.find(':');
          if (colon == std::string::npos) {
            continue;
          }
          std::string key = header_line.substr(0, colon);
          std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
          });
          if (key != "content-length") {
            continue;
          }
          std::string value = header_line.substr(colon + 1);
          while (!value.empty() && value.front() == ' ') {
            value.erase(value.begin());
          }
          try {
            const std::size_t content_length =
                static_cast<std::size_t>(std::stoull(value));
            response_text.reserve(headers_end + 4 + content_length);
          } catch (const std::exception&) {
          }
          break;
        }
        reserved_body = true;
      }
    }
  }
  naim::platform::CloseSocket(fd);
  const std::size_t headers_end = response_text.find("\r\n\r\n");
  const std::string headers =
      headers_end == std::string::npos ? response_text : response_text.substr(0, headers_end);
  PeerHttpResponse response;
  std::istringstream status(headers.substr(0, headers.find("\r\n")));
  std::string version;
  status >> version >> response.status_code;
  std::istringstream header_lines(headers);
  std::string header_line;
  bool first_header = true;
  while (std::getline(header_lines, header_line)) {
    if (!header_line.empty() && header_line.back() == '\r') {
      header_line.pop_back();
    }
    if (first_header) {
      first_header = false;
      continue;
    }
    const std::size_t colon = header_line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    std::string key = header_line.substr(0, colon);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) {
      return static_cast<char>(std::tolower(ch));
    });
    std::string value = header_line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') {
      value.erase(value.begin());
    }
    response.headers[key] = value;
  }
  response.body =
      headers_end == std::string::npos ? std::string{} : response_text.substr(headers_end + 4);
  if (response.status_code >= 400) {
    throw std::runtime_error(
        "peer request failed with status " + std::to_string(response.status_code));
  }
  return response;
}

PeerHttpResponse SendPeerHttpRequest(
    const std::string& endpoint,
    const std::string& path,
    const nlohmann::json& payload) {
  return SendPeerHttpRawRequest(endpoint, path, payload.dump(), "application/json");
}

PeerHttpResponse SendPeerHttpRequestWithRetries(
    const std::string& endpoint,
    const std::string& path,
    const nlohmann::json& payload,
    const std::string& operation) {
  std::string last_error;
  for (int attempt = 1; attempt <= kPeerHttpAttempts; ++attempt) {
    try {
      return SendPeerHttpRequest(endpoint, path, payload);
    } catch (const std::exception& error) {
      last_error = error.what();
      if (attempt == kPeerHttpAttempts) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(250 * attempt));
    }
  }
  throw std::runtime_error(
      operation + " failed after " + std::to_string(kPeerHttpAttempts) +
      " attempts: " + last_error);
}

std::optional<std::uintmax_t> JsonUintmax(
    const nlohmann::json& value,
    const std::string& key) {
  if (!value.contains(key) || !value.at(key).is_number_unsigned()) {
    return std::nullopt;
  }
  return value.at(key).get<std::uintmax_t>();
}

std::string Lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

bool FileMatchesManifest(
    const std::string& path,
    std::uintmax_t expected_size,
    const std::string& expected_sha256) {
  std::error_code error;
  if (!std::filesystem::exists(path, error) || error ||
      !std::filesystem::is_regular_file(path, error) || error) {
    return false;
  }
  const auto size = std::filesystem::file_size(path, error);
  if (error || size != expected_size) {
    return false;
  }
  return expected_sha256.empty() ||
         Lowercase(naim::ComputeFileSha256Hex(path)) == Lowercase(expected_sha256);
}

bool IsSafeAppModelRelativePath(const std::filesystem::path& relative_path) {
  if (relative_path.empty() || relative_path.is_absolute()) {
    return false;
  }
  for (const auto& part : relative_path) {
    const std::string text = part.string();
    if (text.empty() || text == "." || text == "..") {
      return false;
    }
  }
  return true;
}

std::filesystem::path AppModelRelativePathFromManifestFile(const nlohmann::json& file) {
  std::filesystem::path relative_path(file.value("relative_path", std::string{}));
  if (relative_path.empty()) {
    relative_path = std::filesystem::path(file.value("source_path", std::string{})).filename();
  }
  relative_path = relative_path.lexically_normal();
  if (!IsSafeAppModelRelativePath(relative_path)) {
    throw std::runtime_error(
        "app model manifest contains unsafe relative path: " + relative_path.generic_string());
  }
  return relative_path;
}

bool UsesSingleFileAppModelTarget(
    const std::string& target_path,
    const std::vector<nlohmann::json>& files) {
  if (files.size() != 1) {
    return false;
  }
  const std::filesystem::path relative_path = AppModelRelativePathFromManifestFile(files.front());
  return relative_path.filename() == std::filesystem::path(target_path).filename();
}

std::filesystem::path AppModelTargetPathForManifestFile(
    const std::string& target_path,
    const std::vector<nlohmann::json>& files,
    const nlohmann::json& file) {
  if (UsesSingleFileAppModelTarget(target_path, files)) {
    return std::filesystem::path(target_path);
  }
  return std::filesystem::path(target_path) / AppModelRelativePathFromManifestFile(file);
}

bool AppModelManifestAlreadyPresent(
    const std::string& target_path,
    const std::vector<nlohmann::json>& files) {
  for (const auto& file : files) {
    const auto expected_size = JsonUintmax(file, "size_bytes");
    if (!expected_size.has_value()) {
      return false;
    }
    if (!FileMatchesManifest(
            AppModelTargetPathForManifestFile(target_path, files, file).string(),
            *expected_size,
            file.value("sha256", std::string{}))) {
      return false;
    }
  }
  return !files.empty();
}

std::filesystem::path AppModelCacheManifestPath(const std::string& target_path) {
  return std::filesystem::path(target_path + ".naim-model.json");
}

nlohmann::json AppModelCacheRequest(
    const naim::AppModelMountSpec& mount,
    const std::vector<std::string>& source_paths) {
  return nlohmann::json{
      {"source_node_name", mount.source_node_name},
      {"source_paths", source_paths},
  };
}

bool TryUseCachedAppModelManifest(
    const naim::AppModelMountSpec& mount,
    const std::vector<std::string>& source_paths) {
  const auto cache_path = AppModelCacheManifestPath(mount.host_path);
  std::ifstream input(cache_path, std::ios::binary);
  if (!input.is_open()) {
    return false;
  }
  const auto cache = nlohmann::json::parse(input, nullptr, false);
  if (!cache.is_object() || cache.value("version", 0) != 1 ||
      !cache.contains("request") ||
      cache.at("request") != AppModelCacheRequest(mount, source_paths) ||
      !cache.contains("files") || !cache.at("files").is_array()) {
    return false;
  }
  return AppModelManifestAlreadyPresent(
      mount.host_path,
      cache.at("files").get<std::vector<nlohmann::json>>());
}

void WriteAppModelCacheManifest(
    const naim::AppModelMountSpec& mount,
    const std::vector<std::string>& source_paths,
    const std::vector<nlohmann::json>& files) {
  if (!AppModelManifestAlreadyPresent(mount.host_path, files)) {
    throw std::runtime_error("refusing to cache an incomplete app model artifact");
  }
  const auto cache_path = AppModelCacheManifestPath(mount.host_path);
  const auto temp_path = std::filesystem::path(cache_path.string() + ".part");
  std::error_code error;
  std::filesystem::create_directories(cache_path.parent_path(), error);
  if (error) {
    throw std::runtime_error("failed to create app model cache directory: " + error.message());
  }
  {
    std::ofstream output(temp_path, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
      throw std::runtime_error("failed to write app model cache manifest");
    }
    output << nlohmann::json{
                  {"version", 1},
                  {"request", AppModelCacheRequest(mount, source_paths)},
                  {"files", files},
              }.dump(2)
           << '\n';
    if (!output.good()) {
      throw std::runtime_error("failed to flush app model cache manifest");
    }
  }
  std::filesystem::remove(cache_path, error);
  error.clear();
  std::filesystem::rename(temp_path, cache_path, error);
  if (error) {
    std::filesystem::remove(temp_path);
    throw std::runtime_error("failed to finalize app model cache manifest: " + error.message());
  }
}

std::uintmax_t AppModelManifestTotalSize(const std::vector<nlohmann::json>& files) {
  std::uintmax_t total_size = 0;
  for (const auto& file : files) {
    const auto expected_size = JsonUintmax(file, "size_bytes");
    if (!expected_size.has_value()) {
      throw std::runtime_error("app model manifest is missing file size metadata");
    }
    if (file.value("sha256", std::string{}).empty()) {
      throw std::runtime_error("app model manifest is missing file checksum metadata");
    }
    total_size += *expected_size;
  }
  return total_size;
}

void PrepareSingleFileAppModelTarget(const std::string& target_path) {
  std::error_code error;
  const std::filesystem::path path(target_path);
  std::filesystem::create_directories(path.parent_path(), error);
  if (error) {
    throw std::runtime_error("failed to create app model target directory: " + target_path);
  }
  if (!std::filesystem::exists(path, error) || error ||
      std::filesystem::is_regular_file(path, error)) {
    return;
  }
  error.clear();
  std::filesystem::remove_all(path, error);
  if (error) {
    throw std::runtime_error(
        "failed to remove stale app model target '" + target_path + "': " + error.message());
  }
}

// Use only operator settings. Paths in a plane cannot add a library root.
std::vector<std::filesystem::path> LocalModelRoots(const std::string& storage_root) {
  namespace fs = std::filesystem;
  std::vector<fs::path> roots;
  const char* configured = std::getenv("NAIM_NODE_MODEL_LIBRARY_ROOTS");
  if (configured && *configured) {
    const std::string paths(configured);
    for (std::size_t begin = 0; begin < paths.size();) {
      const auto end = std::min(paths.find_first_of(":;", begin), paths.size());
      if (end > begin) roots.emplace_back(paths.substr(begin, end - begin));
      begin = end + 1;
    }
  } else if (fs::path(storage_root).is_absolute()) {
    const auto models = fs::path(storage_root) / "models";
    if (!fs::is_symlink(models)) roots.push_back(models);
  }
  return roots;
}

void CheckLocalModelPath(const std::string& source,
                         const std::vector<std::filesystem::path>& roots) {
  namespace fs = std::filesystem;
  const fs::path path(source);
  if (path.is_absolute() && !HasPlaneControl(source)) {
    for (const auto& root : roots) {
      if (!root.is_absolute() || !IsRelativePlanePath(path.lexically_relative(root).string()))
        continue;
      std::error_code error;
      const auto base = fs::canonical(root, error);
      if (error || base == base.root_path()) continue;
      const auto resolved = fs::weakly_canonical(path, error);
      if (!error && IsRelativePlanePath(resolved.lexically_relative(base).string())) return;
    }
  }
  throw std::runtime_error("local app model must be inside a configured model library");
}

void CopyLocalAppModelDirectory(const std::string& source_path, const std::string& target_path) {
  for (const auto& entry : std::filesystem::recursive_directory_iterator(source_path)) {
    if (entry.is_symlink() || (!entry.is_regular_file() && !entry.is_directory()))
      throw std::runtime_error("local app model directory contains a link or special file");
  }
  std::error_code error;
  const std::filesystem::path target(target_path);
  std::filesystem::create_directories(target.parent_path(), error);
  if (error) {
    throw std::runtime_error("failed to create app model target parent: " + target_path);
  }
  if (std::filesystem::exists(target, error) && !error &&
      !std::filesystem::is_directory(target, error)) {
    error.clear();
    std::filesystem::remove(target, error);
    if (error) {
      throw std::runtime_error(
          "failed to remove stale app model file target '" + target_path +
          "': " + error.message());
    }
  }
  error.clear();
  std::filesystem::create_directories(target, error);
  if (error) {
    throw std::runtime_error("failed to create app model target directory: " + target_path);
  }
  std::filesystem::copy(
      source_path,
      target_path,
      std::filesystem::copy_options::skip_symlinks |
      std::filesystem::copy_options::recursive |
          std::filesystem::copy_options::overwrite_existing,
      error);
  if (error) {
    throw std::runtime_error(
        "failed to copy local app model directory from '" + source_path +
        "' to '" + target_path + "': " + error.message());
  }
}

bool TryMaterializeAppModelMountDirectly(
    int read_assignment_id,
    const std::string& node_name,
    const naim::AppModelMountSpec& mount,
    const std::vector<std::string>& source_paths,
    HostdBackend* backend,
    const std::function<void(const std::string&, const std::string&, int)>& publish) {
  if (backend == nullptr || mount.source_node_name.empty()) {
    return false;
  }

  const nlohmann::json ticket =
      backend->RequestFileTransferTicket(node_name, mount.source_node_name, source_paths, read_assignment_id);
  if (ticket.value("status", std::string{}) != "issued") {
    return false;
  }
  const std::string ticket_id = ticket.value("ticket_id", std::string{});
  const std::string peer_endpoint = ticket.value("source_endpoint", std::string{});
  if (ticket_id.empty() || peer_endpoint.empty()) {
    return false;
  }

  publish(
      "app-model-direct",
      "Checking direct app model transfer from storage node " + mount.source_node_name + ".",
      20);
  const PeerHttpResponse manifest_response = SendPeerHttpRequestWithRetries(
      peer_endpoint,
      "/peer/v1/files/manifest",
      nlohmann::json{
          {"ticket_id", ticket_id},
          {"source_paths", source_paths},
          {"defer_sha256", false},
      },
      "direct app model manifest request");
  const nlohmann::json manifest = nlohmann::json::parse(manifest_response.body, nullptr, false);
  if (manifest.is_discarded() || manifest.value("phase", std::string{}) != "manifest-ready" ||
      !manifest.contains("files") || !manifest.at("files").is_array()) {
    return false;
  }
  const auto files = manifest.at("files").get<std::vector<nlohmann::json>>();
  const std::uintmax_t total_size = AppModelManifestTotalSize(files);
  if (AppModelManifestAlreadyPresent(mount.host_path, files)) {
    WriteAppModelCacheManifest(mount, source_paths, files);
    publish("app-model-ready", "Using cached app model artifact.", 72);
    return true;
  }

  std::error_code error;
  const bool single_file_target = UsesSingleFileAppModelTarget(mount.host_path, files);
  const std::filesystem::path staging_root =
      single_file_target ? std::filesystem::path{} : std::filesystem::path(mount.host_path + ".part");
  if (single_file_target) {
    PrepareSingleFileAppModelTarget(mount.host_path);
  } else {
    std::filesystem::remove_all(staging_root, error);
    error.clear();
    std::filesystem::create_directories(staging_root, error);
    if (error) {
      throw std::runtime_error(
          "failed to create app model direct staging directory: " + error.message());
    }
  }

  std::uintmax_t completed_bytes = 0;
  for (const auto& file : files) {
    const auto expected_size = JsonUintmax(file, "size_bytes");
    if (!expected_size.has_value()) {
      throw std::runtime_error("app model manifest is missing file size metadata");
    }
    const std::string expected_sha256 = file.value("sha256", std::string{});
    const std::filesystem::path final_path =
        AppModelTargetPathForManifestFile(mount.host_path, files, file);
    const std::filesystem::path target_path =
        single_file_target ? std::filesystem::path(mount.host_path + ".part")
                           : staging_root / AppModelRelativePathFromManifestFile(file);
    std::filesystem::create_directories(target_path.parent_path(), error);
    if (error) {
      throw std::runtime_error(
          "failed to create app model direct target directory: " + error.message());
    }
    error.clear();
    std::filesystem::remove(target_path, error);
    std::ofstream output(target_path, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
      throw std::runtime_error("failed to open app model direct target: " + target_path.string());
    }

    std::uintmax_t offset = 0;
    while (offset < *expected_size) {
      const PeerChunkStreamResult chunk = StreamPeerChunkToOutput(
          peer_endpoint,
          nlohmann::json{
              {"ticket_id", ticket_id},
              {"source_path", file.value("source_path", source_paths.front())},
              {"offset", offset},
              {"max_bytes", kAppModelPeerChunkBytes},
          },
          output);
      if (chunk.bytes_written == 0 && offset < *expected_size) {
        throw std::runtime_error("direct app model transfer returned an empty non-final chunk");
      }
      if (!output.good()) {
        throw std::runtime_error(
            "failed to write app model direct target: " + target_path.string());
      }
      offset += chunk.bytes_written;
      const int percent =
          total_size > 0
              ? 20 + static_cast<int>(
                         (static_cast<double>(completed_bytes + offset) /
                          static_cast<double>(total_size)) *
                         50.0)
              : 60;
      publish(
          "app-model-direct",
          "Copying app model artifact directly from storage node " + mount.source_node_name + ".",
          percent);
    }
    output.close();
    if (!output.good()) {
      throw std::runtime_error("failed to close app model direct target: " + target_path.string());
    }
    if (!FileMatchesManifest(target_path.string(), *expected_size, expected_sha256)) {
      throw std::runtime_error("direct app model artifact checksum mismatch: " + target_path.string());
    }
    if (single_file_target) {
      std::filesystem::rename(target_path, final_path, error);
      if (error) {
        throw std::runtime_error("failed to finalize app model direct target: " + error.message());
      }
    }
    completed_bytes += *expected_size;
  }

  if (!single_file_target) {
    std::filesystem::remove_all(mount.host_path, error);
    error.clear();
    std::filesystem::rename(staging_root, mount.host_path, error);
    if (error) {
      throw std::runtime_error(
          "failed to finalize app model direct directory: " + error.message());
    }
  }
  WriteAppModelCacheManifest(mount, source_paths, files);
  publish("app-model-ready", "App model artifact is ready.", 72);
  return true;
}

void ValidatePlaneMountRoots(const naim::DesiredState& state,
                             const std::string& node_name,
                             const std::string& storage_root,
                             const std::optional<std::string>& runtime_root) {
  const HostdMountRoots roots("NAIM_NODE_PLANE_MOUNT_ROOTS",
                             {storage_root, runtime_root.value_or("")});
  if (!roots.Enabled()) return;
  for (const auto& disk : state.disks) roots.Validate(disk.host_path);
  for (const auto& instance : state.instances) {
    for (const auto& model : instance.app_model_mounts) {
      if (!model.host_path.empty()) roots.Validate(model.host_path);
    }
  }
  if (const auto& model = state.bootstrap_model; model && model->local_path && !model->local_path->empty() &&
      model->materialization_mode == "reference" &&
      (model->source_node_name.value_or("").empty() || *model->source_node_name == node_name)) {
    roots.Validate(*model->local_path);
  }
}

void WriteDesiredStateSnapshot(
    const HostdDesiredStatePathSupport& path_support,
    const naim::DesiredState& desired_node_state,
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) {
  const auto snapshot_path =
      path_support.DesiredStateSnapshotPathForNode(desired_node_state, node_name);
  if (!snapshot_path.has_value()) {
    return;
  }
  const auto snapshot_text = naim::SerializeDesiredStateJson(desired_node_state);
  HostdFileSupport().WriteStateSnapshot(
      *snapshot_path,
      snapshot_text);
  const auto live_snapshot_path =
      path_support.LiveManagedPathForRuntimePath(*snapshot_path, storage_root, runtime_root);
  // Some native installs expose the same managed disk through a legacy alias.
  // Read filesystem identity to avoid a second write through that alias.
  std::error_code mirror_error;
  if (live_snapshot_path.has_value() && *live_snapshot_path != *snapshot_path &&
      !std::filesystem::equivalent(*snapshot_path, *live_snapshot_path, mirror_error)) {
    HostdFileSupport().WriteStateSnapshot(*live_snapshot_path, snapshot_text);
  }
}

void MaterializeAppModelMount(
    int read_assignment_id,
    const naim::DesiredState& desired_node_state,
    const std::string& node_name,
    const naim::InstanceSpec& instance,
    const naim::AppModelMountSpec& mount,
    const std::string& storage_root,
    HostdBackend* backend,
    const HostdDesiredStateApplySupport::ProgressPublisher& publish_progress) {
  if (mount.host_path.empty() || mount.mount_path.empty() || mount.source_path.empty()) {
    if (mount.required) {
      throw std::runtime_error(
          "app model mount '" + mount.name + "' for instance '" + instance.name +
          "' is missing source, host, or mount path");
    }
    return;
  }

  const std::vector<std::string> source_paths =
      mount.source_paths.empty() ? std::vector<std::string>{mount.source_path}
                                 : mount.source_paths;
  const std::string& source_path = mount.source_path;
  auto publish = [&](const std::string& phase, const std::string& detail, int percent) {
    if (publish_progress) {
      publish_progress(
          phase,
          "Materializing app model",
          detail,
          percent,
          desired_node_state.plane_name,
          node_name);
    }
  };

  const bool local = mount.source_node_name.empty() || mount.source_node_name == node_name;
  if (local) {
    const auto roots = LocalModelRoots(storage_root);
    CheckLocalModelPath(source_path, roots);
    for (const auto& path : source_paths) CheckLocalModelPath(path, roots);
  }

  std::error_code error;
  if (local && std::filesystem::exists(source_path, error) && !error &&
      std::filesystem::is_directory(source_path, error) && !error) {
    CopyLocalAppModelDirectory(std::filesystem::canonical(source_path).string(), mount.host_path);
    publish("app-model-ready", "Using app model directory from local storage.", 72);
    return;
  }

  const std::string first_source_path = source_paths.empty() ? source_path : source_paths.front();

  if (local && source_paths.size() == 1 && std::filesystem::exists(first_source_path, error) && !error &&
      std::filesystem::is_regular_file(first_source_path, error) && !error) {
    PrepareSingleFileAppModelTarget(mount.host_path);
    if (std::filesystem::exists(mount.host_path, error) && !error &&
        std::filesystem::is_regular_file(mount.host_path, error) && !error &&
        std::filesystem::equivalent(first_source_path, mount.host_path, error) && !error) {
      return;
    }
    error.clear();
    std::filesystem::copy_file(
        first_source_path,
        mount.host_path,
        std::filesystem::copy_options::overwrite_existing,
        error);
    if (error) {
      throw std::runtime_error(
          "failed to copy local app model artifact from '" + first_source_path +
          "' to '" + mount.host_path + "': " + error.message());
    }
    publish("app-model-ready", "Using app model artifact from local storage.", 72);
    return;
  }

  if (TryUseCachedAppModelManifest(mount, source_paths)) {
    publish("app-model-ready", "Using verified cached app model artifact.", 72);
    return;
  }

  if (backend == nullptr) {
    if (mount.required) {
      throw std::runtime_error(
          "app model mount '" + mount.name +
          "' requires controller relay because the source path is not local");
    }
    return;
  }

  try {
    if (TryMaterializeAppModelMountDirectly(
            read_assignment_id,
            node_name,
            mount,
            source_paths,
            backend,
            publish)) {
      return;
    }
  } catch (const std::exception& direct_error) {
    publish(
        "app-model-relay",
        "Direct app model transfer is unavailable; falling back to controller relay: " +
            std::string(direct_error.what()),
        20);
  }

  publish("app-model-manifest", "Requesting app model manifest from storage node.", 20);
  const nlohmann::json manifest_request = backend->RequestModelArtifactManifest(
      node_name,
      mount.source_node_name,
      source_paths, read_assignment_id);
  if (manifest_request.value("status", std::string{}) != "queued") {
    throw std::runtime_error(
        "controller did not queue app model manifest relay: " +
        manifest_request.value("message", std::string("unknown error")));
  }
  const int manifest_assignment_id = manifest_request.value("assignment_id", 0);
  if (manifest_assignment_id <= 0) {
    throw std::runtime_error("controller returned invalid app model manifest assignment id");
  }

  nlohmann::json manifest = nlohmann::json::object();
  bool manifest_ready = false;
  for (int attempt = 0; attempt < kAppModelPollAttempts; ++attempt) {
    const nlohmann::json poll = backend->LoadModelArtifactManifest(node_name, manifest_assignment_id);
    const std::string status = poll.value("status", std::string{});
    if (status == "failed" || status == "superseded" || status == "denied") {
      throw std::runtime_error(
          "app model manifest relay failed: " +
          poll.value("status_message", std::string("unknown error")));
    }
    if (status == "applied") {
      manifest = poll.contains("progress") && poll.at("progress").is_object()
                     ? poll.at("progress")
                     : nlohmann::json::object();
      if (manifest.value("phase", std::string{}) != "manifest-ready" ||
          !manifest.contains("files") ||
          !manifest.at("files").is_array()) {
        throw std::runtime_error("app model manifest relay applied without manifest payload");
      }
      manifest_ready = true;
      break;
    }
    std::this_thread::sleep_for(kAppModelPollInterval);
  }
  if (!manifest_ready) {
    throw std::runtime_error("timed out waiting for app model manifest relay");
  }

  const auto files = manifest.at("files").get<std::vector<nlohmann::json>>();
  const std::uintmax_t total_size = AppModelManifestTotalSize(files);
  if (AppModelManifestAlreadyPresent(mount.host_path, files)) {
    WriteAppModelCacheManifest(mount, source_paths, files);
    publish("app-model-ready", "Using cached app model artifact.", 72);
    return;
  }

  const bool single_file_target = UsesSingleFileAppModelTarget(mount.host_path, files);
  const std::filesystem::path staging_root =
      single_file_target ? std::filesystem::path{} : std::filesystem::path(mount.host_path + ".part");
  if (single_file_target) {
    PrepareSingleFileAppModelTarget(mount.host_path);
  } else {
    std::filesystem::remove_all(staging_root, error);
    error.clear();
    std::filesystem::create_directories(staging_root, error);
    if (error) {
      throw std::runtime_error(
          "failed to create app model relay staging directory: " + error.message());
    }
  }

  std::uintmax_t completed_bytes = 0;
  for (const auto& file : files) {
    const auto expected_size = JsonUintmax(file, "size_bytes");
    if (!expected_size.has_value()) {
      throw std::runtime_error("app model manifest is missing file size metadata");
    }
    const std::string expected_sha256 = file.value("sha256", std::string{});
    const std::filesystem::path final_path =
        AppModelTargetPathForManifestFile(mount.host_path, files, file);
    const std::filesystem::path target_path =
        single_file_target ? std::filesystem::path(mount.host_path + ".part")
                           : staging_root / AppModelRelativePathFromManifestFile(file);
    std::filesystem::create_directories(target_path.parent_path(), error);
    if (error) {
      throw std::runtime_error(
          "failed to create app model relay target directory: " + error.message());
    }
    error.clear();
    std::filesystem::remove(target_path, error);
    std::ofstream output(target_path, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
      throw std::runtime_error("failed to open app model relay target: " + target_path.string());
    }

    std::uintmax_t offset = 0;
    bool eof = false;
    while (!eof) {
      const nlohmann::json request = backend->RequestModelArtifactChunk(
          node_name,
          manifest_request.value("source_node_name", mount.source_node_name),
          file.value("source_path", first_source_path),
          offset,
          kAppModelChunkBytes, read_assignment_id);
      if (request.value("status", std::string{}) != "queued") {
        throw std::runtime_error(
            "controller did not queue app model chunk relay: " +
            request.value("message", std::string("unknown error")));
      }
      const int chunk_assignment_id = request.value("assignment_id", 0);
      if (chunk_assignment_id <= 0) {
        throw std::runtime_error("controller returned invalid app model chunk assignment id");
      }

      bool chunk_ready = false;
      for (int attempt = 0; attempt < kAppModelPollAttempts; ++attempt) {
        const nlohmann::json poll = backend->LoadModelArtifactChunk(node_name, chunk_assignment_id);
        const std::string status = poll.value("status", std::string{});
        if (status == "failed" || status == "superseded" || status == "denied") {
          throw std::runtime_error(
              "app model chunk relay failed: " +
              poll.value("status_message", std::string("unknown error")));
        }
        if (status == "applied") {
          const nlohmann::json progress =
              poll.contains("progress") && poll.at("progress").is_object()
                  ? poll.at("progress")
                  : nlohmann::json::object();
          if (progress.value("phase", std::string{}) != "chunk-ready") {
            throw std::runtime_error("app model chunk relay applied without chunk payload");
          }
          const auto progress_offset = JsonUintmax(progress, "offset").value_or(offset);
          if (progress_offset != offset) {
            throw std::runtime_error("app model chunk relay returned an unexpected offset");
          }
          const std::vector<unsigned char> bytes =
              naim::DecodeBytesBase64(progress.value("bytes_base64", std::string{}));
          if (bytes.empty() && !progress.value("eof", false)) {
            throw std::runtime_error("app model chunk relay returned an empty non-final chunk");
          }
          if (!bytes.empty()) {
            output.write(
                reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
            if (!output.good()) {
              throw std::runtime_error(
                  "failed to write app model relay target: " + target_path.string());
            }
          }
          const auto next_offset =
              JsonUintmax(progress, "next_offset").value_or(offset + bytes.size());
          offset = next_offset;
          eof = progress.value("eof", false);
          const int percent =
              total_size > 0
                  ? 20 + static_cast<int>(
                             (static_cast<double>(completed_bytes + offset) /
                              static_cast<double>(total_size)) *
                             50.0)
                  : 60;
          publish(
              "app-model-copy",
              "Copying app model artifact through controller relay.",
              percent);
          chunk_ready = true;
          break;
        }
        std::this_thread::sleep_for(kAppModelPollInterval);
      }
      if (!chunk_ready) {
        throw std::runtime_error("timed out waiting for app model chunk relay");
      }
    }

    output.close();
    if (!output.good()) {
      throw std::runtime_error("failed to close app model relay target: " + target_path.string());
    }
    if (!FileMatchesManifest(target_path.string(), *expected_size, expected_sha256)) {
      throw std::runtime_error("app model artifact checksum mismatch: " + target_path.string());
    }
    if (single_file_target) {
      std::filesystem::rename(target_path, final_path, error);
      if (error) {
        throw std::runtime_error("failed to finalize app model relay target: " + error.message());
      }
    }
    completed_bytes += *expected_size;
  }

  if (!single_file_target) {
    std::filesystem::remove_all(mount.host_path, error);
    error.clear();
    std::filesystem::rename(staging_root, mount.host_path, error);
    if (error) {
      throw std::runtime_error(
          "failed to finalize app model relay directory: " + error.message());
    }
  }

  WriteAppModelCacheManifest(mount, source_paths, files);
  publish("app-model-ready", "App model artifact is ready.", 72);
}

void MaterializeAppModelMounts(
    int read_assignment_id,
    const naim::DesiredState& desired_node_state,
    const std::string& node_name,
    const std::string& storage_root,
    HostdBackend* backend,
    const HostdDesiredStateApplySupport::ProgressPublisher& publish_progress) {
  for (const auto& instance : desired_node_state.instances) {
    if (instance.node_name != node_name || instance.app_model_mounts.empty()) {
      continue;
    }
    for (const auto& mount : instance.app_model_mounts) {
      MaterializeAppModelMount(
          read_assignment_id,
          desired_node_state,
          node_name,
          instance,
          mount,
          storage_root,
          backend,
          publish_progress);
    }
  }
}

}  // namespace

HostdDesiredStateApplySupport::HostdDesiredStateApplySupport(
    const HostdDesiredStatePathSupport& path_support,
    const HostdDesiredStateApplyPlanSupport& apply_plan_support,
    const HostdDiskRuntimeSupport& disk_runtime_support,
    const HostdPostDeploySupport& post_deploy_support,
    const HostdLocalStateRepository& local_state_repository,
    const HostdLocalRuntimeStateSupport& local_runtime_state_support,
    const HostdBootstrapModelSupport& bootstrap_model_support,
    const ComposeSettings& compose)
    : path_support_(path_support),
      apply_plan_support_(apply_plan_support),
      disk_runtime_support_(disk_runtime_support),
      post_deploy_support_(post_deploy_support),
      local_state_repository_(local_state_repository),
      local_runtime_state_support_(local_runtime_state_support),
      bootstrap_model_support_(bootstrap_model_support),
      compose_(compose) {}

void HostdDesiredStateApplySupport::AdoptDesiredNodeState(
    const naim::DesiredState& desired_node_state,
    const std::string& artifacts_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const std::optional<int>& desired_generation) const {
  const std::string node_name =
      local_state_repository_.RequireSingleNodeName(desired_node_state);
  const std::string& plane_name = desired_node_state.plane_name;
  const auto compose_plan = HostdModelDeviceAdmission{}.Admit(
      RequireNodeComposePlan(desired_node_state, node_name));
  const std::filesystem::path compose_path =
      std::filesystem::path(artifacts_root) / plane_name / node_name / "docker-compose.yml";

  std::cout << "hostd adopt-state-ops\n";
  std::cout << "artifacts_root=" << artifacts_root << "\n";
  if (runtime_root.has_value()) {
    std::cout << "runtime_root=" << *runtime_root << "\n";
  }
  std::cout << "compose=" << compose_path.string() << "\n";

  ValidateDesiredNodeStateForCurrentHost(desired_node_state, ComposeMode::Skip);
  RequireEquivalentTextFile(
      compose_path,
      naim::RenderComposeYaml(compose_plan),
      "docker compose artifact");

  for (const auto& instance : desired_node_state.instances) {
    if (instance.role != naim::InstanceRole::Infer) {
      continue;
    }
    const auto runtime_config_path =
        path_support_.ControlFilePathForNode(
            desired_node_state,
            node_name,
            naim::InferRuntimeConfigRelativePath(instance.name));
    if (!runtime_config_path.has_value()) {
      throw std::runtime_error(
          "cannot adopt live state: failed to resolve infer runtime config path");
    }
    std::cout << "infer_runtime_config=" << *runtime_config_path << "\n";
    RequireEquivalentJsonFile(
        *runtime_config_path,
        naim::RenderInferRuntimeConfigJsonForInstance(desired_node_state, instance.name),
        "infer runtime config");
  }

  auto saved_generation = desired_generation;
  if (!saved_generation) {
    // Recovery can replace an unreadable record after the live state passed verification.
    try {
      saved_generation =
          local_state_repository_.LoadLocalAppliedGeneration(state_root, node_name, plane_name);
    } catch (const std::exception&) {
      std::cerr << "hostd warning: adopting without the previous generation for " << plane_name << "\n";
    }
  }
  local_state_repository_.SaveLocalAppliedState(
      state_root, node_name, desired_node_state, plane_name, saved_generation);
  local_state_repository_.RewriteAggregateLocalState(state_root, node_name);
  std::cout << "adopted live state for node=" << node_name
            << " plane=" << plane_name << "\n";
}

void HostdDesiredStateApplySupport::ApplyDesiredNodeState(
    const naim::DesiredState& desired_node_state,
    const std::string& artifacts_root,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    ComposeMode compose_mode,
    const std::string& source_label,
    const std::optional<int>& desired_generation,
    const std::optional<int>& assignment_id,
    HostdBackend* backend,
    const ProgressPublisher& publish_progress) const {
  const std::string node_name =
      local_state_repository_.RequireSingleNodeName(desired_node_state);
  ValidatePlaneMountRoots(desired_node_state, node_name, storage_root, runtime_root);
  const std::string& plane_name = desired_node_state.plane_name;
  auto [current_local_state, applied_generation] =
      local_state_repository_.LoadPlaneSnapshot(state_root, node_name, plane_name);
  const auto saved_generation = desired_generation ? desired_generation : applied_generation;
  if (current_local_state.has_value()) {
    current_local_state = path_support_.ReconcileAppliedDiskPaths(
        std::move(*current_local_state), desired_node_state);
  }
  auto execution_plan = HostdDesiredStateDisplaySupport::ResolveNodeExecutionPlan(
      naim::BuildNodeExecutionPlans(current_local_state, desired_node_state, artifacts_root),
      current_local_state,
      desired_node_state,
      node_name,
      artifacts_root);
  auto compose_plan = RequireNodeComposePlan(desired_node_state, node_name);
  const auto bind_prepared_model = [&] {
    const auto active = bootstrap_model_support_.PreparedModelSeed(desired_node_state, node_name);
    for (auto& seed : compose_plan.model_control_seeds) {
      if (!active.has_value() && !seed.runtime_configs.empty() && compose_mode == ComposeMode::Exec)
        throw std::runtime_error("Model startup needs the current trusted bootstrap receipt");
      seed.active_model_json = active.value_or("");
    }
  };
  const bool generation_changed =
      desired_generation.has_value() &&
      (!applied_generation.has_value() || *desired_generation != *applied_generation);
  if (generation_changed && execution_plan.operations.empty() &&
      !desired_node_state.instances.empty()) {
    execution_plan.operations.push_back(
        naim::HostOperation{
            naim::HostOperationKind::WriteComposeFile,
            execution_plan.compose_file_path,
            "re-render compose artifact for desired generation",
        });
    execution_plan.operations.push_back(
        naim::HostOperation{
            naim::HostOperationKind::ComposeUp,
            execution_plan.compose_file_path,
            "reconcile runtime for desired generation",
        });
  }

  std::cout << source_label << "\n";
  std::cout << "artifacts_root=" << artifacts_root << "\n";
  std::cout << "state_path="
            << HostdLocalStatePathSupport().LocalPlaneStatePath(
                   state_root,
                   node_name,
                   plane_name)
            << "\n";
  if (desired_generation.has_value()) {
    std::cout << "desired_generation=" << *desired_generation << "\n";
  }
  if (applied_generation.has_value()) {
    std::cout << "applied_generation=" << *applied_generation << "\n";
  }
  if (runtime_root.has_value()) {
    std::cout << "runtime_root=" << *runtime_root << "\n";
  }
  if (const auto runtime_config_path =
          path_support_.InferRuntimeConfigPathForNode(desired_node_state, node_name)) {
    std::cout << "infer_runtime_config=" << *runtime_config_path << "\n";
    std::cout << "infer_runtime_summary="
              << HostdDesiredStateDisplaySupport::RuntimeConfigSummary(desired_node_state)
              << "\n";
  }
  std::cout << "compose_mode="
            << (compose_mode == ComposeMode::Exec ? "exec" : "skip") << "\n";

  ValidateDesiredNodeStateForCurrentHost(desired_node_state, compose_mode);

  auto maybe_publish_progress =
      [&](const std::string& phase,
          const std::string& title,
          const std::string& detail,
          int percent,
          const std::string& current_plane_name,
          const std::string& current_node_name) {
        if (publish_progress) {
          publish_progress(
              phase,
              title,
              detail,
              percent,
              current_plane_name,
              current_node_name);
        }
      };

  const auto require_infer_model_ready = [&] {
    if (compose_mode != ComposeMode::Exec || !NodeHasInferInstance(desired_node_state)) {
      return;
    }
    const auto active = bootstrap_model_support_.PreparedModelSeed(desired_node_state, node_name);
    if (!active.has_value() || active->empty()) {
      throw std::runtime_error("Refusing to start infer without the current trusted bootstrap receipt");
    }
  };

  // The applied state is saved before this wait, because the wait reads it. A
  // retry after a failed wait thus finds no local changes, and it must wait
  // again: otherwise it reports a runtime that does not start as applied.
  const auto wait_for_runtime_ready = [&] {
    maybe_publish_progress(
        "waiting-runtime-ready",
        "Waiting for runtime readiness",
        "Runtime was started; waiting for infer and worker observation to converge.",
        97,
        plane_name,
        node_name);
    if (NodeHasInferInstance(desired_node_state)) {
      local_runtime_state_support_.WaitForLocalRuntimeStatus(
          state_root,
          node_name,
          plane_name,
          kRuntimeReadyTimeout);
    }
    local_runtime_state_support_.WaitForLocalInstanceRuntimeStatuses(
        state_root,
        node_name,
        plane_name,
        apply_plan_support_.ExpectedRuntimeStatusCountForComposePlan(compose_plan),
        kRuntimeReadyTimeout);
  };

  const HostdPeerImageSupport::Source peer_images{backend, node_name, state_root};
  const auto app_image_targets = current_local_state.has_value()
      ? HostdDesiredStateApplyPlanSupport::AppImageUpdateTargets(*current_local_state, desired_node_state)
      : std::vector<std::string>{};
  if (!app_image_targets.empty() && apply_plan_support_.ApplyAppImageUpdates(
          compose_plan, execution_plan.compose_file_path, app_image_targets, compose_mode,
          &peer_images)) {
    local_state_repository_.SaveLocalAppliedState(
        state_root, node_name, desired_node_state, plane_name, saved_generation);
    local_state_repository_.RewriteAggregateLocalState(state_root, node_name);
    maybe_publish_progress("completed", "Assignment complete",
        "Application images were updated; other runtime services were retained.",
        100, plane_name, node_name);
    return;
  }

  // A cold start can leave a managed image detached while its mount point is
  // an empty directory. Mount every desired disk before writing control files.
  // Otherwise the snapshot itself becomes directory-backed payload and blocks
  // the managed image from being mounted.
  disk_runtime_support_.EnsureDesiredDisksReady(
      backend,
      desired_node_state,
      storage_root,
      runtime_root);
  WriteDesiredStateSnapshot(
      path_support_,
      desired_node_state,
      node_name,
      storage_root,
      runtime_root);

  if (execution_plan.operations.empty()) {
    std::cout << "no local changes for node=" << node_name << "\n";
    const HostdFileSupport file_support;
    disk_runtime_support_.PersistDiskRuntimeStateForDesiredDisks(
        backend,
        desired_node_state,
        storage_root,
        runtime_root,
        "disk runtime verified by hostd");
    if (!desired_node_state.instances.empty()) {
      bootstrap_model_support_.BootstrapPlaneModelIfNeeded(
          desired_node_state,
          node_name,
          backend,
          assignment_id);
      bind_prepared_model();
      apply_plan_support_.PrepareModelState(compose_plan, compose_mode);
      require_infer_model_ready();
      for (const auto& instance : desired_node_state.instances) {
        if (instance.role != naim::InstanceRole::Infer || compose_mode == ComposeMode::Exec) {
          continue;
        }
        const auto runtime_config_path = path_support_.ControlFilePathForNode(
            desired_node_state,
            node_name,
            naim::InferRuntimeConfigRelativePath(instance.name));
        if (!runtime_config_path.has_value()) {
          throw std::runtime_error(
              "cannot restore infer runtime config: failed to resolve control path");
        }
        file_support.WriteTextFile(
            *runtime_config_path,
            naim::RenderInferRuntimeConfigJsonForInstance(
                desired_node_state,
                instance.name));
      }
      const auto compose_artifact_path =
          std::filesystem::path(artifacts_root) / plane_name / node_name /
          "docker-compose.yml";
      file_support.WriteTextFile(
          compose_artifact_path.string(),
          naim::RenderComposeYaml(compose_mode == ComposeMode::Exec
              ? HostdModelDeviceAdmission{}.Admit(compose_plan) : compose_plan));
    }
    MaterializeAppModelMounts(
        assignment_id.value_or(0),
        desired_node_state,
        node_name,
        storage_root,
        backend,
        maybe_publish_progress);
    if (desired_node_state.instances.empty()) {
      maybe_publish_progress(
          "stopping-runtime",
          "Stopping runtime",
          "Ensuring stale compose runtime is stopped on the node.",
          92,
          plane_name,
          node_name);
      apply_plan_support_.StopAndRemoveComposeArtifact(
          artifacts_root,
          plane_name,
          node_name,
          compose_mode);
    }
    if (HostdDesiredStateApplyPlanSupport::IsDesiredNodeStateEmpty(desired_node_state)) {
      local_state_repository_.RemoveLocalAppliedPlaneState(
          state_root,
          node_name,
          plane_name);
    } else {
      local_state_repository_.SaveLocalAppliedState(
          state_root, node_name, desired_node_state, plane_name, saved_generation);
    }
    local_state_repository_.RewriteAggregateLocalState(state_root, node_name);
    if (compose_mode == ComposeMode::Exec && !desired_node_state.instances.empty()) {
      wait_for_runtime_ready();
    }
    maybe_publish_progress(
        "completed",
        "Assignment complete",
        "No local changes were required for the node.",
        100,
        plane_name,
        node_name);
    return;
  }

  bootstrap_model_support_.BootstrapPlaneModelIfNeeded(
      desired_node_state,
      node_name,
      backend,
      assignment_id);
  bind_prepared_model();
  require_infer_model_ready();
  MaterializeAppModelMounts(
      assignment_id.value_or(0),
      desired_node_state,
      node_name,
      storage_root,
      backend,
      maybe_publish_progress);

  apply_plan_support_.ApplyNodePlan(
      execution_plan,
      desired_node_state,
      compose_plan,
      storage_root,
      runtime_root,
      compose_mode,
      backend,
      maybe_publish_progress,
      &peer_images);
  if (desired_node_state.instances.empty()) {
    maybe_publish_progress(
        "stopping-runtime",
        "Stopping runtime",
        "Ensuring stale compose runtime is stopped on the node.",
        92,
        plane_name,
        node_name);
    apply_plan_support_.StopAndRemoveComposeArtifact(
        artifacts_root,
        plane_name,
        node_name,
        compose_mode);
  }
  disk_runtime_support_.PersistDiskRuntimeStateForRemovedDisks(
      backend,
      current_local_state,
      execution_plan);
  disk_runtime_support_.PersistDiskRuntimeStateForDesiredDisks(
      backend,
      desired_node_state,
      storage_root,
      runtime_root,
      "disk runtime applied by hostd");
  if (HostdDesiredStateApplyPlanSupport::IsDesiredNodeStateEmpty(desired_node_state)) {
    local_state_repository_.RemoveLocalAppliedPlaneState(
        state_root,
        node_name,
        plane_name);
    local_state_repository_.RewriteAggregateLocalState(state_root, node_name);
    return;
  }
  local_state_repository_.SaveLocalAppliedState(
      state_root, node_name, desired_node_state, plane_name, saved_generation);
  local_state_repository_.RewriteAggregateLocalState(state_root, node_name);
  if (compose_mode == ComposeMode::Exec) {
    wait_for_runtime_ready();
    post_deploy_support_.RunIfNeeded(
        desired_node_state,
        node_name,
        artifacts_root,
        storage_root,
        runtime_root,
        state_root,
        desired_generation,
        assignment_id,
        backend);
  }
  maybe_publish_progress(
      "completed",
      "Assignment complete",
      "Desired runtime state was applied on the node.",
      100,
      plane_name,
      node_name);
}

std::string HostdDesiredStateApplySupport::CurrentHostPlatform() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

const naim::NodeInventory* HostdDesiredStateApplySupport::FindNodeInventory(
    const naim::DesiredState& desired_node_state,
    const std::string& node_name) {
  for (const auto& node : desired_node_state.nodes) {
    if (node.name == node_name) {
      return &node;
    }
  }
  return nullptr;
}

bool HostdDesiredStateApplySupport::NodeHasInferInstance(const naim::DesiredState& state) {
  for (const auto& instance : state.instances) {
    if (instance.role == naim::InstanceRole::Infer) {
      return true;
    }
  }
  return false;
}

naim::NodeComposePlan HostdDesiredStateApplySupport::RequireNodeComposePlan(
    const naim::DesiredState& state,
    const std::string& node_name) const {
  const auto plan = naim::FindNodeComposePlan(state, node_name, compose_);
  if (!plan.has_value()) {
    throw std::runtime_error("node '" + node_name + "' not found in compose plan");
  }
  // A plane link needs its key, and the link-in service needs the link address
  // of this node (the controller gets it from the hostd heartbeat).
  for (const auto& service : plan->services) {
    if (service.inference_component != naim::InferenceComponent::Link) continue;
    const auto key = service.environment.find("NAIM_PLANE_LINK_KEY");
    if (key == service.environment.end() || key->second.empty()) {
      throw std::runtime_error("plane link service '" + service.name +
                               "' has no plane link key");
    }
    if (service.labels.contains("io.naim.plane-link") &&
        service.labels.at("io.naim.plane-link") == "in" && service.published_ports.empty()) {
      throw std::runtime_error(
          "plane link service '" + service.name + "' needs the link address of node '" +
          node_name + "'; set NAIM_HOSTD_LINK_ADDRESS for hostd or check that hostd "
          "reaches the controller");
    }
  }
  return *plan;
}

bool HostdDesiredStateApplySupport::NodeUsesManagedRuntimeServices(
    const naim::DesiredState& desired_node_state,
    const std::string& node_name) {
  for (const auto& instance : desired_node_state.instances) {
    if (instance.node_name == node_name) {
      return true;
    }
  }
  return false;
}

bool HostdDesiredStateApplySupport::NodeUsesGpuRuntime(
    const naim::DesiredState& desired_node_state,
    const std::string& node_name) {
  for (const auto& runtime_gpu_node : desired_node_state.runtime_gpu_nodes) {
    if (runtime_gpu_node.enabled && runtime_gpu_node.node_name == node_name) {
      return true;
    }
  }
  for (const auto& instance : desired_node_state.instances) {
    if (instance.node_name == node_name &&
        (instance.role == naim::InstanceRole::Worker ||
         (instance.gpu_device.has_value() && !instance.gpu_device->empty()))) {
      return true;
    }
  }
  if (const auto* node = FindNodeInventory(desired_node_state, node_name);
      node != nullptr && NodeHasConfiguredGpuDevices(*node)) {
    return true;
  }
  return false;
}

void HostdDesiredStateApplySupport::ValidateDesiredNodeStateForCurrentHost(
    const naim::DesiredState& desired_node_state,
    ComposeMode compose_mode) const {
  if (compose_mode != ComposeMode::Exec) {
    return;
  }

  if (desired_node_state.nodes.empty()) {
    throw std::runtime_error("desired node state is empty");
  }
  const std::string node_name = desired_node_state.nodes.front().name;
  const std::string host_platform = CurrentHostPlatform();
  if (const auto* node = FindNodeInventory(desired_node_state, node_name);
      node != nullptr && !node->platform.empty() && node->platform != host_platform) {
    throw std::runtime_error(
        "node '" + node_name + "' targets platform '" + node->platform +
        "', but hostd is running on '" + host_platform + "'");
  }

  if (host_platform == "macos" &&
      NodeUsesManagedRuntimeServices(desired_node_state, node_name) &&
      NodeUsesGpuRuntime(desired_node_state, node_name)) {
    throw std::runtime_error(
        "node '" + node_name +
        "' requests Linux/NVIDIA GPU runtime, but hostd compose exec is unsupported on macOS");
  }
}

}  // namespace naim::hostd
