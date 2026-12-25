#include "naim/host/peer/batch_encoding.h"
#include "naim/host/app/hostd_bootstrap_model_support.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <semaphore>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include <sodium.h>

#include "naim/core/platform_compat.h"
#include "naim/security/crypto_utils.h"
#include "naim/storage/upload_paths.h"

namespace naim::hostd {

namespace fs = std::filesystem;

namespace {

constexpr std::uintmax_t kControllerRelayedChunkBytes = 4ULL * 1024ULL * 1024ULL;
constexpr std::uintmax_t kPeerDirectChunkBytes = 64ULL * 1024ULL * 1024ULL;
constexpr int kControllerRelayedChunkPollAttempts = 600;
constexpr std::chrono::milliseconds kControllerRelayedChunkPollInterval(500);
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

struct PreparedModelArtifactMetadata {
  std::string sha256;
  std::uintmax_t size_bytes = 0;
  std::string kind = "file";
  std::uintmax_t file_count = 0;
};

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

PeerHttpResponse SendPeerHttpRawRequest(
    const std::string& endpoint,
    const std::string& path,
    const std::string& body,
    const std::string& content_type,
    const std::map<std::string, std::string>& extra_headers,
    int timeout_seconds = kPeerHttpTimeoutSeconds);

std::string NormalizeLowercase(std::string value);

int PeerFinalizeTimeoutSeconds() {
  const char* value = std::getenv("NAIM_HOSTD_PEER_FINALIZE_TIMEOUT_SECONDS");
  const int seconds = value ? std::stoi(value) : 900;
  if (seconds < 1 || seconds > 3600)
    throw std::runtime_error("peer finalize timeout must be between 1 and 3600 seconds");
  return seconds;
}

void ApplyPeerSocketTimeouts(naim::platform::SocketHandle fd,
                             int timeout_seconds = kPeerHttpTimeoutSeconds) {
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
  const DWORD timeout_ms = timeout_seconds * 1000;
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
  timeout.tv_sec = timeout_seconds;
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
    const std::string& content_type,
    const std::map<std::string, std::string>& extra_headers = {}) {
  std::ostringstream request;
  request << "POST " << path << " HTTP/1.1\r\n";
  request << "Host: " << target.host << ":" << target.port << "\r\n";
  request << "Connection: close\r\n";
  request << "Content-Type: " << content_type << "\r\n";
  for (const auto& [key, value] : extra_headers) {
    request << key << ": " << value << "\r\n";
  }
  request << "Content-Length: " << body.size() << "\r\n\r\n";
  request << body;
  return request.str();
}

PeerChunkStreamResult StreamPeerChunkToOutput(
    const std::string& endpoint,
    const nlohmann::json& payload,
    std::ostream& output,
    bool require_checksum) {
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
    if (require_checksum && chunk_sha256_it == headers.end()) {
      throw std::runtime_error("direct LAN transfer chunk is missing checksum header");
    }
    if (chunk_sha256_it != headers.end()) {
      std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
      crypto_hash_sha256_final(&context, digest.data());
      if (NormalizeLowercase(Sha256DigestHex(digest)) !=
          NormalizeLowercase(chunk_sha256_it->second)) {
        throw std::runtime_error("direct LAN transfer chunk checksum mismatch");
      }
    }
    naim::platform::CloseSocket(fd);
    return PeerChunkStreamResult{bytes_written};
  } catch (...) {
    naim::platform::CloseSocket(fd);
    throw;
  }
}

PeerHttpResponse SendPeerHttpRequest(
    const std::string& endpoint,
    const std::string& path,
    const nlohmann::json& payload, int timeout_seconds = kPeerHttpTimeoutSeconds) {
  std::map<std::string, std::string> headers;
  const std::string body = payload.dump();
  return SendPeerHttpRawRequest(endpoint, path, body, "application/json", headers, timeout_seconds);
}

PeerHttpResponse SendPeerHttpRawRequest(
    const std::string& endpoint,
    const std::string& path,
    const std::string& body,
    const std::string& content_type,
    const std::map<std::string, std::string>& extra_headers, int timeout_seconds) {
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
  ApplyPeerSocketTimeouts(fd, timeout_seconds);
  std::ostringstream request;
  request << "POST " << path << " HTTP/1.1\r\n";
  request << "Host: " << target.host << ":" << target.port << "\r\n";
  request << "Connection: close\r\n";
  request << "Content-Type: " << content_type << "\r\n";
  for (const auto& [key, value] : extra_headers) {
    request << key << ": " << value << "\r\n";
  }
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
  constexpr std::size_t header_allowance = 64U * 1024U;
  constexpr std::size_t general_response_limit = 64U * 1024U * 1024U + header_allowance;
  const bool download_batch = path == "/peer/v1/files/batch-download";
  const std::size_t header_limit = download_batch ? header_allowance : general_response_limit;
  std::size_t body_limit = naim::storage::kDownloadArchiveLimit;
  PeerHttpResponse response;
  try {
    std::string header_text;
    std::vector<char> buffer(1024 * 1024);
    std::optional<std::size_t> content_length;
    bool headers_complete = false;
    while (true) {
      const auto read_limit = headers_complete
          ? content_length.value_or(body_limit) - response.body.size() + 1
          : header_limit - header_text.size();
      const auto read_size = std::min(buffer.size(), read_limit);
      if (read_size == 0) {
        throw std::runtime_error("The peer response headers exceeded their size limit.");
      }
      const ssize_t count = naim::platform::ReceiveSocket(fd, buffer.data(), read_size, 0);
      if (count < 0) {
        throw std::runtime_error("failed to read peer response: " +
                                 naim::platform::LastSocketErrorMessage());
      }
      if (count == 0) {
        if (!headers_complete) {
          throw std::runtime_error("The peer response ended before its headers were complete.");
        }
        if (content_length && response.body.size() != *content_length) {
          throw std::runtime_error("The peer response ended before its Content-Length was satisfied.");
        }
        break;
      }
      std::string_view bytes(buffer.data(), static_cast<std::size_t>(count));
      if (!headers_complete) {
        const auto search_from = header_text.size() > 3 ? header_text.size() - 3 : 0;
        header_text.append(bytes);
        const auto end = header_text.find("\r\n\r\n", search_from);
        if (end == std::string::npos) {
          continue;
        }
        headers_complete = true;
        const auto body_start = end + 4;
        if (!download_batch) {
          body_limit = general_response_limit - body_start;
        }
        bytes = std::string_view(header_text).substr(body_start);

        std::istringstream lines(header_text.substr(0, end));
        std::string line;
        std::getline(lines, line);
        std::istringstream status(line);
        std::string version;
        status >> version >> response.status_code;
        while (std::getline(lines, line)) {
          if (!line.empty() && line.back() == '\r') {
            line.pop_back();
          }
          const auto colon = line.find(':');
          if (colon == std::string::npos) {
            continue;
          }
          std::string key = NormalizeLowercase(line.substr(0, colon));
          std::string value = line.substr(colon + 1);
          value.erase(0, value.find_first_not_of(" \t"));
          if (key == "content-length") {
            const auto last_nonspace = value.find_last_not_of(" \t");
            const auto* const number_end = value.data() +
                (last_nonspace == std::string::npos ? 0 : last_nonspace + 1);
            std::size_t length = 0;
            const auto parsed = std::from_chars(value.data(), number_end, length);
            if (parsed.ec == std::errc::result_out_of_range || length > body_limit) {
              throw std::runtime_error("The peer response exceeded its size limit.");
            }
            if (parsed.ec != std::errc{} || parsed.ptr != number_end ||
                (content_length && *content_length != length)) {
              throw std::runtime_error("The peer response has an invalid Content-Length.");
            }
            content_length = length;
          }
          response.headers[key] = std::move(value);
        }
        if (content_length || download_batch) {
          response.body.reserve(content_length.value_or(body_limit));
        }
      }
      const auto remaining_body = content_length.value_or(body_limit) - response.body.size();
      if (bytes.size() > remaining_body) {
        throw std::runtime_error("The peer response exceeded its size limit.");
      }
      response.body.append(bytes);
      if (content_length && response.body.size() == *content_length) {
        break;
      }
    }
  } catch (...) {
    naim::platform::CloseSocket(fd);
    throw;
  }
  naim::platform::CloseSocket(fd);
  if (response.status_code >= 400) {
    const auto detail = response.body.substr(0, 512);
    throw std::runtime_error(
        "peer request failed with status " + std::to_string(response.status_code) +
        (detail.empty() ? std::string{} : ": " + detail));
  }
  return response;
}

template <typename Send>
PeerHttpResponse RetryPeerRequest(const std::string& operation, Send&& send_request) {
  std::string last_error;
  for (int attempt = 1; attempt <= kPeerHttpAttempts; ++attempt) {
    try {
      return send_request();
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

PeerHttpResponse SendPeerHttpRequestWithRetries(
    const std::string& endpoint, const std::string& path, const nlohmann::json& payload,
    const std::string& operation, int timeout_seconds = kPeerHttpTimeoutSeconds) {
  return RetryPeerRequest(operation, [&] {
    return SendPeerHttpRequest(endpoint, path, payload, timeout_seconds);
  });
}

std::optional<std::uintmax_t> JsonUintmax(const nlohmann::json& payload, const std::string& key) {
  if (!payload.contains(key) || !payload.at(key).is_number_unsigned()) {
    return std::nullopt;
  }
  return payload.at(key).get<std::uintmax_t>();
}

std::string BuildManifestCanonicalText(const std::vector<nlohmann::json>& files) {
  std::vector<nlohmann::json> sorted_files = files;
  std::sort(
      sorted_files.begin(),
      sorted_files.end(),
      [](const nlohmann::json& lhs, const nlohmann::json& rhs) {
        const int lhs_root = lhs.value("root_index", 0);
        const int rhs_root = rhs.value("root_index", 0);
        if (lhs_root != rhs_root) {
          return lhs_root < rhs_root;
        }
        return lhs.value("relative_path", std::string{}) <
               rhs.value("relative_path", std::string{});
      });
  std::string canonical = "naim-model-manifest-v1\n";
  for (const auto& file : sorted_files) {
    canonical += "file ";
    canonical += std::to_string(file.value("root_index", 0));
    canonical += " ";
    canonical += file.value("relative_path", std::string{});
    canonical += " ";
    canonical += std::to_string(JsonUintmax(file, "size_bytes").value_or(0));
    canonical += " ";
    canonical += file.value("sha256", std::string{});
    canonical += "\n";
  }
  return canonical;
}

std::string ComputeManifestSha256Hex(const std::vector<nlohmann::json>& files) {
  return naim::ComputeSha256Hex(BuildManifestCanonicalText(files));
}

std::string NormalizeLowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

std::string EnvString(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string{} : std::string(value);
}

bool EndsWithIgnoreCase(const std::string& value, const std::string& suffix) {
  if (value.size() < suffix.size()) {
    return false;
  }
  return NormalizeLowercase(value.substr(value.size() - suffix.size())) ==
         NormalizeLowercase(suffix);
}

bool PreparedModelRequestMatches(
    const nlohmann::json& cached_signature,
    const nlohmann::json& expected_request) {
  if (cached_signature == expected_request) {
    return true;
  }
  if (!cached_signature.is_object() ||
      !cached_signature.contains("request") ||
      !cached_signature.at("request").is_object()) {
    return false;
  }
  return cached_signature.at("request") == expected_request;
}

std::optional<PreparedModelArtifactMetadata> PreparedModelArtifactMetadataFromSignature(
    const nlohmann::json& cached_signature,
    const fs::path& prepared_path) {
  if (!cached_signature.is_object() ||
      !cached_signature.contains("artifact") ||
      !cached_signature.at("artifact").is_object()) {
    return std::nullopt;
  }
  const auto& artifact = cached_signature.at("artifact");
  const std::string kind = artifact.value("kind", std::string("file"));
  const std::string sha256 = artifact.value("sha256", std::string{});
  const auto size_bytes = JsonUintmax(artifact, "size_bytes");
  if (kind == "directory") {
    const auto expected_file_count = JsonUintmax(artifact, "file_count");
    std::error_code error;
    if (!size_bytes.has_value() || !expected_file_count.has_value() ||
        !fs::is_directory(prepared_path, error) || error) {
      return std::nullopt;
    }
    std::uintmax_t current_size = 0;
    std::uintmax_t current_file_count = 0;
    for (fs::recursive_directory_iterator it(prepared_path, error), end;
         !error && it != end;
         it.increment(error)) {
      if (!it->is_regular_file(error) || error) {
        continue;
      }
      current_size += it->file_size(error);
      if (error) {
        return std::nullopt;
      }
      ++current_file_count;
    }
    if (error || current_size != *size_bytes || current_file_count != *expected_file_count) {
      return std::nullopt;
    }
    return PreparedModelArtifactMetadata{
        "",
        current_size,
        "directory",
        current_file_count,
    };
  }
  if (sha256.empty() || !size_bytes.has_value() || *size_bytes == 0) {
    return std::nullopt;
  }
  std::error_code error;
  const auto current_size = fs::file_size(prepared_path, error);
  if (error || current_size != *size_bytes) {
    return std::nullopt;
  }
  return PreparedModelArtifactMetadata{sha256, *size_bytes, "file", 1};
}

nlohmann::json BuildPreparedModelSignature(
    const nlohmann::json& request,
    const PreparedModelArtifactMetadata& metadata) {
  return nlohmann::json{
      {"version", 2},
      {"request", request},
      {"artifact",
       nlohmann::json{
           {"kind", metadata.kind},
           {"sha256", metadata.sha256},
           {"size_bytes", metadata.size_bytes},
           {"file_count", metadata.file_count},
       }},
  };
}

PreparedModelArtifactMetadata BuildDirectoryArtifactMetadata(const fs::path& path) {
  PreparedModelArtifactMetadata metadata;
  metadata.kind = "directory";
  std::error_code error;
  for (fs::recursive_directory_iterator it(path, error), end;
       !error && it != end;
       it.increment(error)) {
    if (!it->is_regular_file(error) || error) {
      continue;
    }
    metadata.size_bytes += it->file_size(error);
    if (error) {
      throw std::runtime_error(
          "failed to inspect prepared model directory: " + path.string());
    }
    ++metadata.file_count;
  }
  if (error) {
    throw std::runtime_error(
        "failed to inspect prepared model directory: " + path.string());
  }
  return metadata;
}

}  // namespace

HostdBootstrapModelSupport::HostdBootstrapModelSupport(
    const HostdBootstrapModelArtifactSupport& artifact_support,
    const HostdBootstrapActiveModelSupport& active_model_support,
    const HostdBootstrapTransferSupport& transfer_support,
    const HostdCommandSupport& command_support,
    const HostdFileSupport& file_support,
    const HostdReportingSupport& reporting_support)
    : artifact_support_(artifact_support),
      active_model_support_(active_model_support),
      transfer_support_(transfer_support),
      command_support_(command_support),
      file_support_(file_support),
      reporting_support_(reporting_support) {}

void HostdBootstrapModelSupport::PublishAssignmentProgress(
    HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const std::string& phase,
    const std::string& title,
    const std::string& detail,
    int percent,
    const std::string& plane_name,
    const std::string& node_name,
    const std::optional<std::uintmax_t>& bytes_done,
    const std::optional<std::uintmax_t>& bytes_total) const {
  reporting_support_.PublishAssignmentProgress(
      backend,
      assignment_id,
      reporting_support_.BuildAssignmentProgressPayload(
          phase,
          title,
          detail,
          percent,
          plane_name,
          node_name,
          bytes_done,
          bytes_total));
}

bool HostdBootstrapModelSupport::TryUseReferenceBootstrapModel(
    const naim::DesiredState& state,
    const std::string& node_name,
    const naim::BootstrapModelSpec& bootstrap_model,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (bootstrap_model.materialization_mode != "reference" ||
      !bootstrap_model.local_path.has_value() ||
      bootstrap_model.local_path->empty()) {
    return false;
  }

  std::error_code error;
  if (!fs::exists(*bootstrap_model.local_path, error) || error) {
    if (bootstrap_model.source_node_name.has_value() &&
        !bootstrap_model.source_node_name->empty()) {
      return false;
    }
    throw std::runtime_error(
        "bootstrap model reference path does not exist: " + *bootstrap_model.local_path);
  }

  PublishAssignmentProgress(
      backend,
      assignment_id,
      "using-model-reference",
      "Using model reference",
      "Using the configured model path directly without copying it into the plane shared disk.",
      72,
      state.plane_name,
      node_name);
  PruneUnusedSharedBootstrapArtifactsForReference(
      state,
      node_name,
      *bootstrap_model.local_path);
  active_model_support_.PrepareBootstrapActiveModel(
      state,
      node_name,
      *bootstrap_model.local_path,
      *bootstrap_model.local_path);
  return true;
}

void HostdBootstrapModelSupport::PruneUnusedSharedBootstrapArtifactsForReference(
    const naim::DesiredState& state,
    const std::string& node_name,
    const std::string& reference_path) const {
  const auto artifacts = artifact_support_.BuildArtifacts(state, node_name);
  if (artifacts.empty()) {
    return;
  }

  const fs::path artifact_root = fs::path(artifacts.front().target_host_path).parent_path();
  const auto& shared_disk = artifact_support_.RequirePlaneSharedDiskForNode(state, node_name);
  std::error_code error;
  const fs::path normalized_shared_root =
      fs::weakly_canonical(fs::path(shared_disk.host_path), error);
  if (error) {
    throw std::runtime_error(
        "failed to resolve the plane shared disk: " + error.message());
  }
  const fs::path normalized_artifact_root = fs::weakly_canonical(artifact_root, error);
  if (error) {
    throw std::runtime_error(
        "failed to resolve the plane bootstrap artifact root: " + error.message());
  }
  const fs::path relative_root = normalized_artifact_root.lexically_relative(normalized_shared_root);
  if (relative_root.empty() || relative_root == "." || relative_root.is_absolute() ||
      *relative_root.begin() == "..") {
    throw std::runtime_error(
        "bootstrap model artifact root is outside the plane shared disk: " +
        normalized_artifact_root.string());
  }

  if (!fs::exists(normalized_artifact_root, error)) {
    if (error) {
      throw std::runtime_error(
          "failed to inspect plane bootstrap artifact root: " + error.message());
    }
    return;
  }

  const fs::path normalized_reference = fs::weakly_canonical(fs::path(reference_path), error);
  if (error) {
    throw std::runtime_error(
        "failed to resolve the bootstrap model reference: " + error.message());
  }
  if (normalized_reference == normalized_artifact_root) {
    return;
  }
  for (const auto& entry : fs::directory_iterator(normalized_artifact_root)) {
    const fs::path entry_path = fs::weakly_canonical(entry.path(), error);
    if (error) {
      throw std::runtime_error(
          "failed to resolve a plane bootstrap artifact: " + error.message());
    }
    const fs::path reference_relative = normalized_reference.lexically_relative(entry_path);
    const bool entry_owns_reference =
        !reference_relative.empty() && !reference_relative.is_absolute() &&
        *reference_relative.begin() != "..";
    if (entry_owns_reference) {
      continue;
    }
    fs::remove_all(entry_path, error);
    if (error) {
      throw std::runtime_error(
          "failed to remove unused plane bootstrap artifact '" + entry_path.string() +
          "': " + error.message());
    }
  }
}

void HostdBootstrapModelSupport::AcquireStorageArtifact(
    const std::string& source_node, const std::string& source_path,
    const std::string& target_path, const std::string& sha256,
    const std::string& node_name, HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const StorageDownloadGrant *grant) const {
  if (source_node.empty() || (!grant && source_node == node_name) || sha256.size() != 64 ||
      !std::all_of(sha256.begin(), sha256.end(), [](unsigned char ch) { return std::isxdigit(ch); })) {
    throw std::runtime_error("remote training artifact requires another storage node and SHA-256");
  }
  const auto verify_archive = [&](const std::string& path) {
    if (grant && grant->may_continue && !grant->may_continue())
      throw std::runtime_error("The controller input copy was stopped.");
    const auto total = fs::file_size(path);
    auto last = std::chrono::steady_clock::now();
    return naim::ComputeFileSha256Hex(path, [&](std::uintmax_t done) {
      if (grant && grant->may_continue && !grant->may_continue())
        throw std::runtime_error("The controller input copy was stopped.");
      const auto now = std::chrono::steady_clock::now();
      if (done != 0 && done != total && now - last < std::chrono::seconds(2)) return;
      last = now;
      PublishAssignmentProgress(
          backend, assignment_id, "verifying-input-archive", "Checking input archive",
          "Checking SHA-256 for " + fs::path(target_path).filename().string() +
              " from storage node " + source_node + ".",
          total ? static_cast<int>(100.0 * done / total) : 100,
          "training-input", node_name, done, total);
    });
  };
  if (fs::is_regular_file(target_path) &&
      NormalizeLowercase(verify_archive(target_path)) == NormalizeLowercase(sha256)) return;
  if (!grant && fs::exists(source_path)) {
    throw std::runtime_error("remote artifact source path also exists locally; refusing ambiguous source");
  }
  naim::DesiredState state;
  state.plane_name = "training-input";
  naim::BootstrapModelSpec source;
  source.source_node_name = source_node;
  source.local_path = source_path;
  source.sha256 = sha256;
  if (!TryAcquireControllerRelayedBootstrapModel(state, node_name, source, target_path,
                                                false, backend, assignment_id, grant,
                                                verify_archive)) {
    throw std::runtime_error("training artifact checksum mismatch");
  }
}

bool HostdBootstrapModelSupport::TryAcquireControllerRelayedBootstrapModel(
    const naim::DesiredState& state,
    const std::string& node_name,
    const naim::BootstrapModelSpec& bootstrap_model,
    const std::string& target_path,
    const bool write_active_model,
    HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const StorageDownloadGrant *grant,
    const std::function<std::string(const std::string&)>& input_digest) const {
  if (!bootstrap_model.local_path.has_value() ||
      bootstrap_model.local_path->empty() ||
      !bootstrap_model.source_node_name.has_value() ||
      bootstrap_model.source_node_name->empty()) {
    return false;
  }

  if (backend == nullptr) {
    throw std::runtime_error(
        "bootstrap model source_node_name requires a controller backend for model relay");
  }

  std::vector<std::string> source_paths = bootstrap_model.source_paths;
  if (source_paths.empty()) {
    source_paths.push_back(*bootstrap_model.local_path);
  }
  for (auto& source_path : source_paths) {
    source_path = fs::path(source_path).lexically_normal().string();
    if (source_path.empty() || source_path.front() != '/') {
      throw std::runtime_error(
          "bootstrap model controller relay requires absolute source paths");
    }
  }
  std::sort(source_paths.begin(), source_paths.end());
  source_paths.erase(std::unique(source_paths.begin(), source_paths.end()), source_paths.end());

  bool all_sources_exist_locally = !source_paths.empty();
  std::error_code error;
  for (const auto& source_path : source_paths) {
    all_sources_exist_locally =
        all_sources_exist_locally && fs::exists(source_path, error) && !error;
    error.clear();
  }
  if (!grant && all_sources_exist_locally) {
    return false;
  }

  PublishAssignmentProgress(
      backend,
      assignment_id,
      "acquiring-model",
      "Acquiring model",
      "Checking direct LAN transfer from storage node " +
          *bootstrap_model.source_node_name + ".",
      20,
      state.plane_name,
      node_name);

  nlohmann::json manifest = nlohmann::json::object();
  bool manifest_ready = false;
  bool use_peer_direct = false;
  std::string peer_ticket_id;
  std::string peer_endpoint;
  std::uintmax_t peer_chunk_bytes = kPeerDirectChunkBytes;
  auto grant_refreshed = std::chrono::steady_clock::time_point::min();
  const auto load_ticket = [&] {
    if (grant && grant->may_continue && !grant->may_continue())
      throw std::runtime_error("The controller input copy was stopped.");
    auto ticket = grant ? grant->ticket() : backend->RequestFileTransferTicket(
        node_name, *bootstrap_model.source_node_name, source_paths, assignment_id.value_or(0));
    grant_refreshed = std::chrono::steady_clock::now();
    if (grant) {
      if (ticket.value("status", std::string{}) != "issued" ||
          ticket.value("requester_kind", std::string{}) != "controller")
        throw std::runtime_error("The source controller refused the selected file grant.");
      peer_chunk_bytes = std::min(kPeerDirectChunkBytes,
          ticket.at("max_chunk_bytes").get<std::uintmax_t>());
      if (!peer_chunk_bytes) throw std::runtime_error("The file grant has no chunk bound.");
    }
    return ticket;
  };
  try {
    const nlohmann::json ticket = load_ticket();
    if (ticket.value("status", std::string{}) == "issued") {
      peer_ticket_id = ticket.value("ticket_id", std::string{});
      peer_endpoint = ticket.value("source_endpoint", std::string{});
      const PeerHttpResponse peer_manifest = SendPeerHttpRequestWithRetries(
          peer_endpoint,
          "/peer/v1/files/manifest",
          nlohmann::json{
              {"ticket_id", peer_ticket_id},
              {"source_paths", source_paths},
              {"defer_sha256", true},
          },
          "direct LAN manifest request");
      manifest = nlohmann::json::parse(peer_manifest.body);
      if (manifest.value("phase", std::string{}) == "manifest-ready" &&
          manifest.contains("files") &&
          manifest.at("files").is_array()) {
        manifest_ready = true;
        use_peer_direct = true;
      }
    }
  } catch (const std::exception& error) {
    if (grant) throw;
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "acquiring-model",
        "Acquiring model",
        "Direct LAN transfer is unavailable; falling back to controller relay: " +
            std::string(error.what()),
        20,
        state.plane_name,
        node_name);
  }

  if (!manifest_ready) {
    if (grant) throw std::runtime_error("The approved source did not return a valid file manifest.");
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "acquiring-model",
        "Acquiring model",
        "Requesting bootstrap model manifest from storage node " +
            *bootstrap_model.source_node_name + ".",
        20,
        state.plane_name,
        node_name);
    const nlohmann::json manifest_request = backend->RequestModelArtifactManifest(
        node_name,
        *bootstrap_model.source_node_name,
        source_paths, assignment_id.value_or(0));
    if (manifest_request.value("status", std::string{}) != "queued") {
      throw std::runtime_error(
          "controller did not queue model artifact manifest relay: " +
          manifest_request.value("message", std::string("unknown error")));
    }
    const int manifest_assignment_id = manifest_request.value("assignment_id", 0);
    if (manifest_assignment_id <= 0) {
      throw std::runtime_error("controller returned invalid model artifact manifest assignment id");
    }

    for (int attempt = 0; attempt < kControllerRelayedChunkPollAttempts; ++attempt) {
      const nlohmann::json poll =
          backend->LoadModelArtifactManifest(node_name, manifest_assignment_id);
      const std::string status = poll.value("status", std::string{});
      if (status == "failed" || status == "superseded" || status == "denied") {
        throw std::runtime_error(
            "model artifact manifest relay failed: " +
            poll.value("status_message", std::string("unknown error")));
      }
      if (status == "applied") {
        manifest = poll.contains("progress") && poll.at("progress").is_object()
                       ? poll.at("progress")
                       : nlohmann::json::object();
        if (manifest.value("phase", std::string{}) != "manifest-ready" ||
            !manifest.contains("files") ||
            !manifest.at("files").is_array()) {
          throw std::runtime_error("model artifact manifest relay applied without manifest payload");
        }
        manifest_ready = true;
        break;
      }
      std::this_thread::sleep_for(kControllerRelayedChunkPollInterval);
    }
  }
  if (!manifest_ready) {
    throw std::runtime_error("timed out waiting for model artifact manifest relay");
  }

  std::vector<nlohmann::json> files = manifest.at("files").get<std::vector<nlohmann::json>>();
  if (files.empty()) {
    throw std::runtime_error("model artifact manifest is empty");
  }
  std::sort(files.begin(), files.end(), [](const nlohmann::json& lhs, const nlohmann::json& rhs) {
    const int lhs_root = lhs.value("root_index", 0);
    const int rhs_root = rhs.value("root_index", 0);
    if (lhs_root != rhs_root) {
      return lhs_root < rhs_root;
    }
    return lhs.value("relative_path", std::string{}) <
           rhs.value("relative_path", std::string{});
  });
  const bool deferred_peer_sha256 =
      use_peer_direct && manifest.value("sha256_deferred", false);
  for (const auto& file : files) {
    if (!JsonUintmax(file, "size_bytes").has_value()) {
      throw std::runtime_error("model artifact manifest is missing file size metadata");
    }
    if (!deferred_peer_sha256 && file.value("sha256", std::string{}).empty()) {
      throw std::runtime_error("model artifact manifest is missing file checksum metadata");
    }
  }
  const std::string manifest_sha256 = manifest.value("manifest_sha256", std::string{});
  const std::string computed_manifest_sha256 = ComputeManifestSha256Hex(files);
  if (manifest_sha256.empty() ||
      NormalizeLowercase(manifest_sha256) != NormalizeLowercase(computed_manifest_sha256)) {
    throw std::runtime_error("model artifact manifest checksum mismatch");
  }

  bool directory_transfer = false;
  if (manifest.contains("roots") && manifest.at("roots").is_array()) {
    for (const auto& root : manifest.at("roots")) {
      directory_transfer =
          directory_transfer || root.value("kind", std::string{}) == "directory";
    }
  }
  if (input_digest) {
    if (directory_transfer || files.size() != 1 || !bootstrap_model.sha256) {
      throw std::runtime_error("Training input requires a single file and an expected checksum.");
    }
    const auto advertised = files.front().value("sha256", std::string{});
    if (!advertised.empty() &&
        NormalizeLowercase(advertised) != NormalizeLowercase(*bootstrap_model.sha256)) {
      throw std::runtime_error("training artifact checksum mismatch in manifest");
    }
  } else if (bootstrap_model.sha256.has_value()) {
    const std::string expected_artifact_sha256 =
        (!directory_transfer && files.size() == 1)
            ? files.front().value("sha256", std::string{})
            : manifest_sha256;
    if (expected_artifact_sha256.empty()) {
      throw std::runtime_error(
          "bootstrap model artifact checksum cannot be verified from a deferred peer manifest");
    }
    if (NormalizeLowercase(*bootstrap_model.sha256) !=
        NormalizeLowercase(expected_artifact_sha256)) {
      throw std::runtime_error("bootstrap model artifact checksum mismatch in manifest");
    }
  }

  std::vector<std::string> target_paths;
  target_paths.reserve(files.size());
  const fs::path target_root =
      directory_transfer ? fs::path(target_path + ".partdir") : fs::path(target_path).parent_path();
  if (directory_transfer) {
    fs::create_directories(target_root);
  }

  for (std::size_t index = 0; index < files.size(); ++index) {
    const std::string relative_path =
        fs::path(files[index].value("relative_path", std::string{})).lexically_normal().generic_string();
    if (relative_path.empty() || relative_path == "." || relative_path.front() == '/' ||
        relative_path == ".." || relative_path.rfind("../", 0) == 0) {
      throw std::runtime_error("model artifact manifest contains unsafe relative path");
    }
    fs::path resolved_target;
    if (directory_transfer) {
      resolved_target = target_root / relative_path;
    } else if (files.size() == 1) {
      resolved_target = target_path;
    } else {
      resolved_target = fs::path(target_path).parent_path() / relative_path;
    }
    target_paths.push_back(resolved_target.string());
  }

  // AcquireStorageArtifact has already checked the target against the input
  // digest. A deferred manifest must not turn a same-size mismatch into a hit.
  bool already_present = !input_digest;
  for (std::size_t index = 0; already_present && index < files.size(); ++index) {
    const auto expected_size = JsonUintmax(files[index], "size_bytes");
    const auto current_size = transfer_support_.FileSizeIfExists(target_paths[index]);
    already_present = expected_size && current_size && *expected_size == *current_size;
    const std::string expected_sha256 = files[index].value("sha256", std::string{});
    if (already_present && !expected_sha256.empty()) {
      already_present =
          NormalizeLowercase(naim::ComputeFileSha256Hex(target_paths[index])) ==
          NormalizeLowercase(expected_sha256);
    }
  }
  if (already_present) {
    if (directory_transfer) {
      fs::remove_all(target_path, error);
      fs::rename(target_root, target_path);
    }
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "using-cached-model",
        "Using cached model",
        "Using the model artifact already present in the plane shared disk.",
        72,
        state.plane_name,
        node_name);
    if (write_active_model) {
      active_model_support_.PrepareBootstrapActiveModel(
          state,
          node_name,
          directory_transfer ? target_path : target_paths.front());
    }
    return true;
  }

  const std::uintmax_t aggregate_total =
      JsonUintmax(manifest, "bytes_total").value_or(std::uintmax_t{0});
  std::uintmax_t aggregate_done = 0;
  for (std::size_t file_index = 0; file_index < files.size(); ++file_index) {
    const std::string source_path = files[file_index].value("source_path", std::string{});
    const std::string file_target_path = target_paths[file_index];
    const std::uintmax_t expected_size =
        JsonUintmax(files[file_index], "size_bytes").value_or(0);
    const std::string expected_file_sha256 =
        files[file_index].value("sha256", std::string{});
    const auto completed_size =
        input_digest ? std::nullopt : transfer_support_.FileSizeIfExists(file_target_path);
    if (completed_size && *completed_size == expected_size &&
        (expected_file_sha256.empty() ||
         NormalizeLowercase(naim::ComputeFileSha256Hex(file_target_path)) ==
             NormalizeLowercase(expected_file_sha256))) {
      aggregate_done += expected_size;
      continue;
    }
    file_support_.EnsureParentDirectory(file_target_path);
    const std::string temp_path = file_target_path + ".part";
    const auto partial = fs::symlink_status(temp_path);
    if (fs::exists(partial) &&
        (!fs::is_regular_file(partial) || fs::hard_link_count(temp_path) != 1)) {
      throw std::runtime_error("The relay download requires a private regular file.");
    }
    std::uintmax_t offset = fs::exists(partial) ? fs::file_size(temp_path) : 0;
    if (offset > expected_size) {
      fs::remove(temp_path);
      offset = 0;
    }
    const std::uintmax_t file_prefix_done = aggregate_done;
    aggregate_done += offset;
    std::ofstream output(
        temp_path,
        std::ios::binary | (offset > 0 ? std::ios::app : std::ios::trunc));
    if (!output.is_open()) {
      throw std::runtime_error("failed to open bootstrap model relay target: " + temp_path);
    }

    bool eof = offset >= expected_size;
    while (!eof) {
      if (grant && grant->may_continue && !grant->may_continue())
        throw std::runtime_error("The controller input copy was stopped.");
      if (grant && std::chrono::steady_clock::now() - grant_refreshed > std::chrono::minutes(5)) {
        const auto renewed = load_ticket();
        peer_ticket_id = renewed.at("ticket_id");
        peer_endpoint = renewed.at("source_endpoint");
      }
      if (use_peer_direct) {
        try {
          const PeerChunkStreamResult peer_chunk = StreamPeerChunkToOutput(
              peer_endpoint,
              nlohmann::json{
                  {"ticket_id", peer_ticket_id},
                  {"source_path", source_path},
                  {"offset", offset},
                  {"max_bytes", peer_chunk_bytes},
              },
              output,
              deferred_peer_sha256);
          if (peer_chunk.bytes_written == 0 && offset < expected_size) {
            throw std::runtime_error("direct LAN transfer returned an empty non-final chunk");
          }
          if (!output.good()) {
            throw std::runtime_error("failed to write bootstrap model direct target: " + temp_path);
          }
          const std::uintmax_t next_offset = offset + peer_chunk.bytes_written;
          aggregate_done += next_offset - offset;
          offset = next_offset;
          eof = offset >= expected_size || peer_chunk.bytes_written < peer_chunk_bytes;
          int percent = 60;
          if (aggregate_total > 0) {
            percent = 20 + static_cast<int>(
                               (static_cast<double>(aggregate_done) / aggregate_total) * 40.0);
            percent = std::clamp(percent, 20, 60);
          }
          const std::optional<std::uintmax_t> aggregate_total_progress =
              aggregate_total > 0 ? std::optional<std::uintmax_t>(aggregate_total)
                                  : std::nullopt;
          PublishAssignmentProgress(
              backend,
              assignment_id,
              "acquiring-model",
              "Acquiring model",
              "Copying bootstrap model directly from storage node " +
                  *bootstrap_model.source_node_name + " over LAN.",
              percent,
              state.plane_name,
              node_name,
              aggregate_done,
              aggregate_total_progress);
          continue;
        } catch (const std::exception& direct_error) {
          output.close();
          if (grant) {
            // The stream writes before it checks the chunk. A retry must
            // start at the last accepted offset, even after a short read.
            if (fs::file_size(temp_path) > offset) fs::resize_file(temp_path, offset);
            throw;
          }
          std::error_code cleanup_error;
          fs::remove(temp_path, cleanup_error);
          output.open(temp_path, std::ios::binary | std::ios::trunc);
          if (!output.is_open()) {
            throw std::runtime_error("failed to reopen bootstrap model relay target: " + temp_path);
          }
          aggregate_done = file_prefix_done;
          offset = 0;
          eof = false;
          use_peer_direct = false;
          PublishAssignmentProgress(
              backend,
              assignment_id,
              "acquiring-model",
              "Acquiring model",
              "Direct LAN transfer failed; continuing through the controller relay: " +
                  std::string(direct_error.what()),
              20,
              state.plane_name,
              node_name,
              aggregate_done,
              aggregate_total > 0 ? std::optional<std::uintmax_t>(aggregate_total)
                                  : std::nullopt);
        }
      }
      const nlohmann::json request = backend->RequestModelArtifactChunk(
          node_name,
          *bootstrap_model.source_node_name,
          source_path,
          offset,
          kControllerRelayedChunkBytes, assignment_id.value_or(0));
      if (request.value("status", std::string{}) != "queued") {
        throw std::runtime_error(
            "controller did not queue model artifact chunk relay: " +
            request.value("message", std::string("unknown error")));
      }
      const int chunk_assignment_id = request.value("assignment_id", 0);
      if (chunk_assignment_id <= 0) {
        throw std::runtime_error("controller returned invalid model artifact chunk assignment id");
      }

      bool chunk_ready = false;
      for (int attempt = 0; attempt < kControllerRelayedChunkPollAttempts; ++attempt) {
        const nlohmann::json poll =
            backend->LoadModelArtifactChunk(node_name, chunk_assignment_id);
        const std::string status = poll.value("status", std::string{});
        if (status == "failed" || status == "superseded" || status == "denied") {
          throw std::runtime_error(
              "model artifact chunk relay failed: " +
              poll.value("status_message", std::string("unknown error")));
        }
        if (status == "applied") {
          const nlohmann::json progress =
              poll.contains("progress") && poll.at("progress").is_object()
                  ? poll.at("progress")
                  : nlohmann::json::object();
          if (progress.value("phase", std::string{}) != "chunk-ready") {
            throw std::runtime_error("model artifact chunk relay applied without chunk payload");
          }
          const auto progress_offset = JsonUintmax(progress, "offset").value_or(offset);
          if (progress_offset != offset) {
            throw std::runtime_error("model artifact chunk relay returned an unexpected offset");
          }
          const std::vector<unsigned char> bytes =
              naim::DecodeBytesBase64(progress.value("bytes_base64", std::string{}));
          if (bytes.empty() && !progress.value("eof", false)) {
            throw std::runtime_error("model artifact chunk relay returned an empty non-final chunk");
          }
          if (!bytes.empty()) {
            output.write(
                reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
            if (!output.good()) {
              throw std::runtime_error("failed to write bootstrap model relay target: " + temp_path);
            }
          }
          const std::uintmax_t next_offset =
              JsonUintmax(progress, "next_offset").value_or(offset + bytes.size());
          aggregate_done += next_offset - offset;
          offset = next_offset;
          eof = progress.value("eof", false);
          int percent = 60;
          if (aggregate_total > 0) {
            percent = 20 + static_cast<int>(
                               (static_cast<double>(aggregate_done) / aggregate_total) * 40.0);
            percent = std::clamp(percent, 20, 60);
          }
          const std::optional<std::uintmax_t> aggregate_total_progress =
              aggregate_total > 0 ? std::optional<std::uintmax_t>(aggregate_total)
                                  : std::nullopt;
          PublishAssignmentProgress(
              backend,
              assignment_id,
              "acquiring-model",
              "Acquiring model",
              "Copying bootstrap model from storage node " + *bootstrap_model.source_node_name +
                  " through the controller.",
              percent,
              state.plane_name,
              node_name,
              aggregate_done,
              aggregate_total_progress);
          chunk_ready = true;
          break;
        }
        std::this_thread::sleep_for(kControllerRelayedChunkPollInterval);
      }
      if (!chunk_ready) {
        throw std::runtime_error("timed out waiting for model artifact chunk relay");
      }
    }

    output.close();
    if (!output.good()) {
      throw std::runtime_error("failed to close bootstrap model relay target: " + temp_path);
    }
    const auto received = fs::file_size(temp_path);
    if (received != expected_size) {
      // A short transfer can resume from its actual length.
      if (received > expected_size) fs::remove(temp_path);
      throw std::runtime_error("model artifact chunk relay file size mismatch: " + file_target_path);
    }
    const auto& expected = input_digest ? *bootstrap_model.sha256 : expected_file_sha256;
    if (!expected.empty()) {
      const auto actual = input_digest ? input_digest(temp_path)
                                       : naim::ComputeFileSha256Hex(temp_path);
      if (NormalizeLowercase(actual) != NormalizeLowercase(expected)) {
        fs::remove(temp_path);
        throw std::runtime_error("model artifact chunk relay file checksum mismatch: " +
                                 file_target_path);
      }
    }
    fs::rename(temp_path, file_target_path);
  }

  std::string active_target_path = target_paths.front();
  if (directory_transfer) {
    fs::remove_all(target_path, error);
    fs::rename(target_root, target_path);
    active_target_path = target_path;
  }
  if (write_active_model) {
    active_model_support_.PrepareBootstrapActiveModel(state, node_name, active_target_path);
  }
  return true;
}

bool HostdBootstrapModelSupport::TryPrepareWorkerBootstrapModel(
    const naim::DesiredState& state,
    const std::string& node_name,
    const naim::BootstrapModelSpec& bootstrap_model,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (bootstrap_model.materialization_mode != "prepare_on_worker") {
    return false;
  }
  if (!bootstrap_model.source_node_name.has_value() ||
      bootstrap_model.source_node_name->empty()) {
    throw std::runtime_error("prepare_on_worker requires source_node_name");
  }

  const std::string target_path = artifact_support_.TargetPath(state, node_name);
  const fs::path target_base(target_path);
  const fs::path output_dir = target_base.parent_path();
  const std::string quantization =
      bootstrap_model.quantization.value_or("base").empty()
          ? std::string("base")
          : bootstrap_model.quantization.value_or("base");
  const std::string source_format =
      NormalizeLowercase(bootstrap_model.source_format.value_or(""));
  const std::string desired_output_format = NormalizeLowercase(
      bootstrap_model.desired_output_format.value_or("gguf"));
  const bool preserve_model_directory =
      state.inference.runtime_engine == "vllm" &&
      source_format == "model-directory" &&
      desired_output_format == "model-directory";
  const bool source_quantization_matches =
      source_format == "gguf" && quantization != "base" &&
      NormalizeLowercase(bootstrap_model.source_quantization.value_or("")) ==
          NormalizeLowercase(quantization);
  const bool should_quantize =
      !preserve_model_directory && quantization != "base" && !source_quantization_matches;
  const fs::path prepared_path = preserve_model_directory
                                     ? target_base
                                     : output_dir / storage::PreparedFilename(
                                           bootstrap_model, target_base);
  const fs::path signature_path = prepared_path.string() + ".naim-prep.json";
  const nlohmann::json signature_request = {
      {"version", 1},
      {"model_id", bootstrap_model.model_id},
      {"source_node_name", *bootstrap_model.source_node_name},
      {"source_paths", bootstrap_model.source_paths},
      {"source_format", bootstrap_model.source_format.value_or("")},
      {"source_quantization", bootstrap_model.source_quantization.value_or("")},
      {"desired_output_format", bootstrap_model.desired_output_format.value_or("gguf")},
      {"quantization", quantization},
      {"served_model_name", bootstrap_model.served_model_name.value_or("")},
  };
  std::error_code error;
  if (fs::exists(prepared_path, error) && fs::exists(signature_path, error)) {
    std::ifstream input(signature_path);
    const auto cached_signature = nlohmann::json::parse(input, nullptr, false);
    if (!cached_signature.is_discarded() &&
        PreparedModelRequestMatches(cached_signature, signature_request)) {
      std::optional<PreparedModelArtifactMetadata> metadata =
          PreparedModelArtifactMetadataFromSignature(cached_signature, prepared_path);
      if (!metadata.has_value() && bootstrap_model.writeback_enabled) {
        const auto size = transfer_support_.FileSizeIfExists(prepared_path.string());
        if (size.has_value() && *size > 0) {
          metadata = PreparedModelArtifactMetadata{
              naim::ComputeFileSha256Hex(prepared_path.string()),
              *size,
              "file",
              1,
          };
          std::ofstream output(signature_path, std::ios::trunc);
          output << BuildPreparedModelSignature(signature_request, *metadata).dump(2) << "\n";
        }
      }
      PublishAssignmentProgress(
          backend,
          assignment_id,
          "using-cached-prepared-model",
          "Using prepared model",
          "Using the existing worker-local prepared model artifact.",
          82,
          state.plane_name,
          node_name);
      active_model_support_.PrepareBootstrapActiveModel(state, node_name, prepared_path.string());
      TryWriteBackPreparedModel(
          state,
          node_name,
          bootstrap_model,
          prepared_path.string(),
          metadata.has_value() ? std::optional<std::string>(metadata->sha256) : std::nullopt,
          metadata.has_value() ? std::optional<std::uintmax_t>(metadata->size_bytes) : std::nullopt,
          backend,
          assignment_id);
      return true;
    }
  }

  fs::create_directories(output_dir, error);
  const auto base_stem = storage::PreparedStem(bootstrap_model, target_base);
  const fs::path staging_root = output_dir / (base_stem + ".prepare");
  std::string source_cache_name = "source";
  if (!bootstrap_model.source_paths.empty()) {
    source_cache_name = fs::path(bootstrap_model.source_paths.front()).filename().string();
  } else if (bootstrap_model.local_path.has_value()) {
    source_cache_name = fs::path(*bootstrap_model.local_path).filename().string();
  }
  if (source_cache_name.empty() || source_cache_name == "." || source_cache_name == "..") {
    source_cache_name = "source";
  }
  const fs::path source_cache = staging_root / source_cache_name;
  fs::create_directories(staging_root, error);

  PublishAssignmentProgress(
      backend,
      assignment_id,
      "acquiring-model",
      "Acquiring model",
      "Copying source model to worker-local preparation cache.",
      18,
      state.plane_name,
      node_name);

  bool acquired = false;
  if (bootstrap_model.local_path.has_value() && fs::exists(*bootstrap_model.local_path, error) &&
      !error) {
    transfer_support_.CopyFileWithProgress(
        *bootstrap_model.local_path,
        source_cache.string(),
        backend,
        assignment_id,
        state.plane_name,
        node_name);
    acquired = true;
  } else {
    acquired = TryAcquireControllerRelayedBootstrapModel(
        state,
        node_name,
        bootstrap_model,
        source_cache.string(),
        false,
        backend,
        assignment_id);
  }
  if (!acquired) {
    throw std::runtime_error("failed to acquire source model for worker preparation");
  }

  fs::remove_all(prepared_path, error);
  PublishAssignmentProgress(
      backend,
      assignment_id,
      should_quantize ? "quantizing-model" : "preparing-model",
      should_quantize ? "Quantizing model" : "Preparing model",
      should_quantize
          ? "Generating requested GGUF quantization on worker."
          : (preserve_model_directory
                 ? "Preserving the ready vLLM model directory on the worker."
                 : source_quantization_matches
                 ? "Selected GGUF already matches requested quantization; caching on worker."
                 : "Preparing GGUF model artifact on worker."),
      68,
      state.plane_name,
      node_name);

  const bool source_is_directory = fs::is_directory(source_cache, error) && !error;
  if (source_is_directory) {
    if (preserve_model_directory) {
      fs::rename(source_cache, prepared_path);
    } else {
      const std::string convert_script =
          !EnvString("NAIM_MODEL_LIBRARY_CONVERT_SCRIPT").empty()
              ? EnvString("NAIM_MODEL_LIBRARY_CONVERT_SCRIPT")
              : EnvString("NAIM_LLAMA_CPP_CONVERT_SCRIPT");
      if (convert_script.empty()) {
        throw std::runtime_error(
            "prepare_on_worker requires NAIM_MODEL_LIBRARY_CONVERT_SCRIPT for directory models");
      }
      const fs::path base_output = staging_root / (base_stem + ".gguf");
      const std::string command =
          "python3 " + command_support_.ShellQuote(convert_script) + " " +
          command_support_.ShellQuote(source_cache.string()) + " --outfile " +
          command_support_.ShellQuote(base_output.string());
      if (!command_support_.RunCommandOk(command)) {
        throw std::runtime_error("failed to convert source model directory to GGUF");
      }
      if (!should_quantize) {
        fs::rename(base_output, prepared_path);
      } else {
        const std::string quantize_bin =
            !EnvString("NAIM_MODEL_LIBRARY_QUANTIZE_BIN").empty()
                ? EnvString("NAIM_MODEL_LIBRARY_QUANTIZE_BIN")
                : EnvString("NAIM_LLAMA_CPP_QUANTIZE");
        if (quantize_bin.empty()) {
          throw std::runtime_error(
              "prepare_on_worker requires NAIM_MODEL_LIBRARY_QUANTIZE_BIN for quantization");
        }
        const std::string command =
            command_support_.ShellQuote(quantize_bin) + " " +
            command_support_.ShellQuote(base_output.string()) + " " +
            command_support_.ShellQuote(prepared_path.string()) + " " +
            command_support_.ShellQuote(quantization);
        if (!command_support_.RunCommandOk(command)) {
          throw std::runtime_error("failed to quantize prepared GGUF model");
        }
        fs::remove(base_output, error);
      }
    }
  } else if (EndsWithIgnoreCase(source_cache.filename().string(), ".gguf") ||
             (source_format == "gguf" && fs::is_regular_file(source_cache, error))) {
    if (!should_quantize) {
      fs::rename(source_cache, prepared_path);
    } else {
      const std::string quantize_bin =
          !EnvString("NAIM_MODEL_LIBRARY_QUANTIZE_BIN").empty()
              ? EnvString("NAIM_MODEL_LIBRARY_QUANTIZE_BIN")
              : EnvString("NAIM_LLAMA_CPP_QUANTIZE");
      if (quantize_bin.empty()) {
        throw std::runtime_error(
            "prepare_on_worker requires NAIM_MODEL_LIBRARY_QUANTIZE_BIN for quantization");
      }
      const std::string command =
          command_support_.ShellQuote(quantize_bin) + " " +
          command_support_.ShellQuote(source_cache.string()) + " " +
          command_support_.ShellQuote(prepared_path.string()) + " " +
          command_support_.ShellQuote(quantization);
      if (!command_support_.RunCommandOk(command)) {
        throw std::runtime_error("failed to quantize prepared GGUF model");
      }
    }
  } else {
    throw std::runtime_error("prepare_on_worker source must be a GGUF file or model directory");
  }

  if (!fs::exists(prepared_path, error) || error) {
    throw std::runtime_error("prepared model artifact was not created: " + prepared_path.string());
  }
  if (!bootstrap_model.keep_source) {
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "cleanup-model-source",
        "Cleaning up source model",
        "Removing worker-local source staging files after preparation.",
        84,
        state.plane_name,
        node_name);
    fs::remove_all(staging_root, error);
  }
  const PreparedModelArtifactMetadata prepared_metadata =
      preserve_model_directory
          ? BuildDirectoryArtifactMetadata(prepared_path)
          : PreparedModelArtifactMetadata{
                naim::ComputeFileSha256Hex(prepared_path.string()),
                transfer_support_.FileSizeIfExists(prepared_path.string()).value_or(0),
                "file",
                1,
            };
  const std::optional<std::uintmax_t> prepared_size =
      prepared_metadata.size_bytes > 0
          ? std::optional<std::uintmax_t>(prepared_metadata.size_bytes)
          : std::nullopt;
  {
    std::ofstream output(signature_path, std::ios::trunc);
    output << BuildPreparedModelSignature(signature_request, prepared_metadata).dump(2) << "\n";
  }
  PublishAssignmentProgress(
      backend,
      assignment_id,
      "prepared-model",
      "Prepared model",
      "Worker-local model artifact is ready.",
      86,
      state.plane_name,
      node_name,
      prepared_size,
      prepared_size);
  active_model_support_.PrepareBootstrapActiveModel(state, node_name, prepared_path.string());
  TryWriteBackPreparedModel(
      state,
      node_name,
      bootstrap_model,
      prepared_path.string(),
      prepared_metadata.sha256.empty() ? std::nullopt
                                       : std::optional<std::string>(prepared_metadata.sha256),
      prepared_metadata.size_bytes == 0
          ? std::nullopt
          : std::optional<std::uintmax_t>(prepared_metadata.size_bytes),
      backend,
      assignment_id);
  return true;
}

void HostdBootstrapModelSupport::UploadStorageArtifactFiles(
    const std::vector<naim::storage::BatchFile> &files,
    const std::string &target, const std::string &node, HostdBackend *backend,
    const std::optional<int> &assignment, const fs::path &temporary,
    const std::function<bool()> &may_continue,
    const std::function<void(const nlohmann::json &)> &progress) const {
  if (!backend || !may_continue)
    throw std::runtime_error("Publication needs an authorized worker task.");
  const auto limits = naim::storage::BatchLimits::FromEnvironment();
  if (const auto root = backend->RegisteredStorageRoot(); !root.empty()) {
    naim::storage::FileBatchStore local(root);
    local.RememberSources(files);
  }
  static std::counting_semaphore<4> channels(
      naim::storage::BatchLimits::FromEnvironment().channels);
  std::mutex queue_mutex, control_mutex, progress_mutex;
  std::atomic<bool> failed{false}, cancelled{false};
  std::size_t cursor = 0, active = 0, completed_batches = 0;
  std::uintmax_t total = 0, done = 0, transferred = 0, reused_bytes = 0;
  std::size_t done_files = 0, reused_files = 0;
  for (const auto &file : files)
    total += file.size_bytes;
  const auto started = std::chrono::steady_clock::now();
  auto next_progress = started;
  const auto check = [&] {
    std::lock_guard lock(control_mutex);
    if (!failed && !may_continue())
      cancelled = true;
    if (failed || cancelled)
      throw std::runtime_error(
          "Publication was stopped. Checked local results are retained.");
  };
  const auto report = [&](bool force = false) {
    const auto now = std::chrono::steady_clock::now();
    if (!progress || (!force && now < next_progress))
      return;
    next_progress = now + std::chrono::seconds(1);
    const auto seconds =
        std::max(0.001, std::chrono::duration<double>(now - started).count());
    progress({{"phase", "publishing"},
              {"title", "Saving checked results"},
              {"files_done", done_files},
              {"files_total", files.size()},
              {"bytes_done", done},
              {"bytes_total", total},
              {"reused_payload_files", reused_files},
              {"reused_bytes", reused_bytes},
              {"transferred_bytes", transferred},
              {"transfer_bytes_per_second", transferred / seconds},
              {"publication_elapsed_seconds", seconds},
              {"active_batches", active},
              {"completed_batches", completed_batches}});
  };
  fs::create_directories(temporary);
  const auto worker = [&] {
    try {
      for (;;) {
        check();
        std::vector<naim::storage::BatchFile> selected;
        std::uintmax_t bytes = 0;
        std::size_t manifest_bytes = 32;
        {
          std::lock_guard lock(queue_mutex);
          if (cursor == files.size())
            return;
          do {
            const auto &file = files[cursor];
            const auto metadata_bytes = 160 + file.relative_path.size() * 6;
            if (!selected.empty() &&
                metadata_bytes > 8 * 1024 * 1024 - manifest_bytes)
              break;
            if (metadata_bytes > 8 * 1024 * 1024 - manifest_bytes)
              throw std::runtime_error(
                  "A single file exceeds the batch metadata limit.");
            manifest_bytes += metadata_bytes;
            if (!selected.empty() && (file.size_bytes > limits.bytes ||
                                      bytes > limits.bytes - file.size_bytes))
              break;
            selected.push_back(file);
            bytes += file.size_bytes;
            ++cursor;
          } while (cursor != files.size() && selected.size() < limits.files &&
                   bytes < limits.bytes);
        }
        channels.acquire();
        struct Release {
          std::counting_semaphore<4> &slots;
          ~Release() { slots.release(); }
        } release{channels};
        check();
        {
          std::lock_guard lock(progress_mutex);
          ++active;
          report();
        }
        const auto manifest = naim::storage::BatchManifest(selected);
        const auto id = naim::ComputeSha256Hex(manifest.dump());
        const auto ticket =
            backend->RequestFileBatchTicket(node, target, manifest, assignment.value_or(0));
        if (ticket.value("status", std::string{}) != "issued" ||
            ticket.value("purpose", std::string{}) != "batch-v1" ||
            ticket.at("sha256") != id)
          throw std::runtime_error(
              "The controller did not authorize this exact batch.");
        const auto endpoint = ticket.at("target_endpoint").get<std::string>();
        const auto ticket_id = ticket.at("ticket_id").get<std::string>();
        struct CancelOnStop {
          std::function<void()> cancel;
          ~CancelOnStop() {
            try {
              cancel();
            } catch (...) {
            }
          }
        } cancellation{[&] {
          if (cancelled)
            SendPeerHttpRequest(endpoint, "/peer/v1/files/batch-cancel",
                                {{"ticket_id", ticket_id}}, 5);
        }};
        const auto start = nlohmann::json::parse(
            SendPeerHttpRequestWithRetries(
                endpoint, "/peer/v1/files/batch-start",
                {{"ticket_id", ticket_id}, {"manifest", manifest}},
                "batch preparation", PeerFinalizeTimeoutSeconds())
                .body);
        if (start.at("batch_id") != id ||
            (start.at("status") != "ready" &&
             start.at("status") != "already_exists"))
          throw std::runtime_error(
              "The storage receiver changed the batch identity.");
        const auto &missing = start.at("missing");
        std::set<std::size_t> seen;
        std::vector<naim::storage::BatchFile> payload;
        std::uintmax_t missing_bytes = 0;
        for (const auto &value : missing) {
          if (!value.is_number_integer() || value < 0)
            throw std::runtime_error(
                "The storage receiver returned an invalid file index.");
          const auto index = value.get<std::size_t>();
          if (index >= selected.size() || !seen.insert(index).second)
            throw std::runtime_error(
                "The storage receiver changed its missing files.");
          auto file = selected[index];
          missing_bytes += file.size_bytes;
          file.relative_path = std::to_string(payload.size());
          payload.push_back(std::move(file));
        }
        if ((start.at("status") == "already_exists") != payload.empty())
          throw std::runtime_error(
              "The storage receiver returned an inconsistent batch state.");
        const auto archive = temporary / (id + ".tar");
        struct Remove {
          fs::path path;
          ~Remove() {
            std::error_code ignored;
            fs::remove(path, ignored);
          }
        } cleanup{archive};
        if (payload.size() == 1 && payload.front().size_bytes > limits.bytes) {
          StorageUploadOptions options;
          options.expected_sha256 = payload.front().sha256;
          options.may_continue = [&] {
            check();
            return true;
          };
          std::string error;
          if (!UploadStorageArtifact(payload.front().source.string(), target,
                                     selected.front().relative_path, node,
                                     backend, assignment, options, &error))
            throw std::runtime_error(error);
          const auto checked = nlohmann::json::parse(
              SendPeerHttpRequestWithRetries(
                  endpoint, "/peer/v1/files/batch-start",
                  {{"ticket_id", ticket_id}, {"manifest", manifest}},
                  "large file checksum confirmation",
                  PeerFinalizeTimeoutSeconds())
                  .body);
          if (checked.at("status") != "already_exists" ||
              checked.at("batch_id") != id || !checked.at("missing").empty())
            throw std::runtime_error(
                "The large canonical file did not pass its pinned checksum.");
          {
            std::lock_guard lock(progress_mutex);
            transferred += missing_bytes;
            report();
          }
        } else if (!payload.empty()) {
          naim::storage::WriteBatchArchive(payload, archive, check);
          auto offset = start.at("next_offset").get<std::uintmax_t>();
          const auto length = fs::file_size(archive);
          if (offset > length)
            throw std::runtime_error(
                "The partial batch exceeds the checked source archive.");
          std::ifstream input(archive, std::ios::binary);
          input.seekg(offset);
          std::vector<char> buffer(4 * 1024 * 1024);
          const bool compress = start.value("chunk_encoding", "") == "zstd";
          while (offset < length) {
            check();
            input.read(buffer.data(), std::min<std::uintmax_t>(
                                          buffer.size(), length - offset));
            const auto count = input.gcount();
            if (count <= 0)
              throw std::runtime_error("The batch archive could not be read.");
            auto encoded = compress ? CompressBatchChunk({buffer.data(), static_cast<std::size_t>(count)})
                                    : std::nullopt;
            std::map<std::string, std::string> headers{
                {"X-Naim-Ticket-Id", ticket_id}, {"X-Naim-Offset", std::to_string(offset)}};
            if (encoded)
              headers.emplace("X-Naim-Chunk-Encoding", "zstd");
            const auto body = encoded ? std::move(*encoded) : std::string(buffer.data(), count);
            const auto response = nlohmann::json::parse(
                RetryPeerRequest("batch chunk", [&] {
                  return SendPeerHttpRawRequest(
                      endpoint, "/peer/v1/files/batch-chunk", body,
                      "application/octet-stream", headers);
                }).body);
            const auto next = response.at("next_offset").get<std::uintmax_t>();
            if (response.at("status") != "chunk_written" ||
                next != offset + static_cast<std::uintmax_t>(count))
              throw std::runtime_error(
                  "The batch acknowledgement changed its byte offset.");
            offset = next;
            {
              std::lock_guard lock(progress_mutex);
              transferred += count;
              report();
            }
          }
        }
        check();
        const auto complete = nlohmann::json::parse(
            SendPeerHttpRequestWithRetries(
                endpoint, "/peer/v1/files/batch-complete",
                {{"ticket_id", ticket_id}}, "batch checksum verification",
                PeerFinalizeTimeoutSeconds())
                .body);
        if (complete.at("status") != "completed" ||
            complete.at("batch_id") != id ||
            complete.at("files_done") != selected.size())
          throw std::runtime_error(
              "The storage receiver did not confirm the complete batch.");
        {
          std::lock_guard lock(progress_mutex);
          --active;
          ++completed_batches;
          done_files += selected.size();
          done += bytes;
          reused_files += selected.size() - payload.size();
          reused_bytes += bytes - missing_bytes;
          report(true);
        }
      }
    } catch (...) {
      failed = true;
      throw;
    }
  };
  std::vector<std::future<void>> workers;
  const auto per_job =
      std::max<std::size_t>(1, limits.channels / limits.publications);
  for (std::size_t i = 0; i < per_job; ++i)
    workers.push_back(std::async(std::launch::async, worker));
  std::exception_ptr failure;
  for (auto &task : workers) {
    try {
      task.get();
    } catch (...) {
      if (!failure)
        failure = std::current_exception();
    }
  }
  if (failure)
    std::rethrow_exception(failure);
}

void HostdBootstrapModelSupport::AcquireStorageArtifactFiles(
    const std::vector<naim::storage::BatchFile> &files,
    const std::string &source, const std::string &node, HostdBackend *backend,
    const std::optional<int> &assignment,
    const std::function<bool()> &may_continue,
    const StorageDownloadGrant *grant) const {
  std::vector<naim::storage::BatchFile> selected;
  std::uintmax_t bytes = 0;
  std::size_t path_bytes = 0;
  const auto check = [&] {
    if (!may_continue())
      throw std::runtime_error("Input preparation was stopped.");
  };
  const auto flush = [&] {
    if (selected.empty())
      return;
    check();
    std::vector<std::string> paths;
    nlohmann::json list = nlohmann::json::array();
    for (const auto &file : selected) {
      paths.push_back(file.relative_path);
      list.push_back({{"source_path", file.relative_path},
                      {"sha256", file.sha256},
                      {"size_bytes", file.size_bytes}});
    }
    const auto ticket =
        grant ? grant->ticket()
              : backend->RequestFileBatchDownloadTicket(node, source, paths, assignment.value_or(0));
    if (ticket.value("status", std::string{}) != "issued")
      throw std::runtime_error("The input batch ticket is unavailable.");
    std::unique_ptr<naim::storage::FileBatchStore> local_cache;
    nlohmann::json local_manifest;
    const auto storage = fs::path(backend->RegisteredStorageRoot());
    if (!grant && !storage.empty() && storage.is_absolute()) {
      std::vector<naim::storage::BatchFile> local_files = selected;
      bool contained = true;
      for (auto &file : local_files) {
        const auto relative = file.source.lexically_relative(storage);
        if (relative.empty() || relative == "." || relative.is_absolute() ||
            std::any_of(relative.begin(), relative.end(),
                        [](const auto &p) { return p == ".."; })) {
          contained = false;
          break;
        }
        file.relative_path = relative.generic_string();
      }
      if (contained) {
        local_cache = std::make_unique<naim::storage::FileBatchStore>(storage);
        local_manifest = naim::storage::BatchManifest(local_files);
        const auto reuse = local_cache->Prepare(
            local_manifest,
            ticket.value("reuse_manifests", nlohmann::json::array()));
        std::vector<naim::storage::BatchFile> missing;
        list = nlohmann::json::array();
        for (const auto &index : reuse.at("missing")) {
          const auto &file = selected.at(index.get<std::size_t>());
          missing.push_back(file);
          list.push_back({{"source_path", file.relative_path},
                          {"sha256", file.sha256},
                          {"size_bytes", file.size_bytes}});
        }
        selected = std::move(missing);
        if (selected.empty()) {
          selected.clear();
          bytes = 0;
          path_bytes = 0;
          return;
        }
      }
    }
    const auto response = SendPeerHttpRequestWithRetries(
        ticket.at("source_endpoint"), "/peer/v1/files/batch-download",
        {{"ticket_id", ticket.at("ticket_id")}, {"files", list}},
        "input batch transfer", PeerFinalizeTimeoutSeconds());
    auto unpack = selected;
    for (std::size_t i = 0; i < unpack.size(); ++i)
      unpack[i].relative_path = std::to_string(i);
    naim::storage::UnpackDownloadBatch(response.body, unpack, check);
    if (local_cache) {
      const auto indexed = local_cache->Prepare(local_manifest);
      if (!indexed.at("missing").empty())
        throw std::runtime_error("The local input cache is incomplete.");
    }
    PublishAssignmentProgress(backend, assignment, "preparing-inputs",
                              "Preparing checked input files",
                              "Received and checked " +
                                  std::to_string(selected.size()) +
                                  " files from " + source + ".",
                              10, "training-artifact", node);
    selected.clear();
    bytes = 0;
    path_bytes = 0;
  };
  for (const auto &file : files) {
    check();
    if (fs::is_regular_file(file.source) && !fs::is_symlink(file.source) &&
        fs::file_size(file.source) == file.size_bytes &&
        naim::ComputeFileSha256Hex(file.source.string()) == file.sha256)
      continue;
    if (file.size_bytes > naim::storage::kDownloadPayloadLimit) {
      flush();
      AcquireStorageArtifact(source, file.relative_path, file.source.string(),
                             file.sha256, node, backend, assignment, grant);
      continue;
    }
    if (selected.size() == naim::storage::kDownloadFileLimit ||
        file.size_bytes > naim::storage::kDownloadPayloadLimit - bytes ||
        file.relative_path.size() > 64U * 1024U - path_bytes)
      flush();
    if (file.relative_path.size() > 64U * 1024U)
      throw std::runtime_error(
          "An input source path exceeds its ticket limit.");
    path_bytes += file.relative_path.size();
    selected.push_back(file);
    bytes += file.size_bytes;
  }
  flush();
}

void HostdBootstrapModelSupport::VerifyStorageArtifactFiles(
    const std::vector<TrainingStorageFile> &files,
    const std::string &source_node, const std::string &node_name,
    HostdBackend *backend, const std::optional<int> &assignment_id,
    const std::function<bool()> &may_continue) const {
  if (!backend || !may_continue || source_node.empty() || files.empty())
    throw std::runtime_error(
        "Storage verification needs a bounded worker task.");
  const auto check = [&] {
    if (!may_continue())
      throw std::runtime_error(
          "Storage verification was stopped. Workspace files were retained.");
  };
  constexpr std::size_t max_files = 128;
  constexpr std::uintmax_t max_bytes = 256ULL * 1024 * 1024;
  std::uintmax_t total = 0, done = 0;
  for (const auto &file : files) {
    if (file.size_bytes > std::numeric_limits<std::uintmax_t>::max() - total)
      throw std::runtime_error("The verification byte count is too large.");
    total += file.size_bytes;
  }
  for (std::size_t begin = 0; begin < files.size();) {
    check();
    std::vector<std::string> relative;
    std::uintmax_t batch_bytes = 0;
    std::size_t end = begin;
    while (end < files.size() && relative.size() < max_files) {
      const auto &file = files[end];
      if (end != begin && file.size_bytes > max_bytes - batch_bytes)
        break;
      const fs::path path(file.relative_path);
      if (path.empty() || path.is_absolute() ||
          path.lexically_normal().generic_string() != file.relative_path ||
          file.relative_path.find('\0') != std::string::npos ||
          file.relative_path.find('\\') != std::string::npos ||
          std::any_of(path.begin(), path.end(), [](const auto &part) {
            return part == "." || part == "..";
          }))
        throw std::runtime_error("The canonical file path is invalid.");
      relative.push_back(file.relative_path);
      batch_bytes += file.size_bytes;
      ++end;
      if (batch_bytes >= max_bytes)
        break;
    }
    auto ticket =
        backend->RequestFileTransferTicket(node_name, source_node, relative, assignment_id.value_or(0));
    while (ticket.value("status", std::string{}) == "not_available") {
      check();
      PublishAssignmentProgress(
          backend, assignment_id, "waiting-for-storage",
          "Waiting for storage connection",
          ticket.value("message", "Waiting for " + source_node + "."),
          total ? 5 + static_cast<int>(90.0 * done / total) : 5,
          "training-artifact", node_name, done, total);
      std::this_thread::sleep_for(std::chrono::seconds(1));
      check();
      ticket =
          backend->RequestFileTransferTicket(node_name, source_node, relative, assignment_id.value_or(0));
    }
    if (ticket.value("status", std::string{}) != "issued")
      throw std::runtime_error(
          "Storage verification ticket was not issued (" +
          ticket.value("status", std::string("unknown")) + "): " +
          ticket.value("message", std::string("No reason was returned.")));
    const auto paths =
        ticket.at("source_paths").get<std::vector<std::string>>();
    if (paths.size() != relative.size())
      throw std::runtime_error(
          "The storage verification ticket changed its files.");
    for (std::size_t i = 0; i < paths.size(); ++i) {
      const fs::path path(paths[i]);
      if (!path.is_absolute() || path.lexically_normal() != path ||
          paths[i].size() <= relative[i].size() ||
          paths[i].compare(paths[i].size() - relative[i].size(),
                           relative[i].size(), relative[i]) != 0 ||
          paths[i][paths[i].size() - relative[i].size() - 1] != '/')
        throw std::runtime_error(
            "The storage ticket changed a canonical file path.");
    }
    check();
    const auto response = SendPeerHttpRequestWithRetries(
        ticket.at("source_endpoint"), "/peer/v1/files/manifest",
        nlohmann::json{{"ticket_id", ticket.at("ticket_id")},
                       {"source_paths", paths},
                       {"defer_sha256", false}},
        "canonical storage verification", PeerFinalizeTimeoutSeconds());
    const auto manifest = nlohmann::json::parse(response.body);
    const auto measured = manifest.at("files");
    const auto roots = manifest.at("roots");
    if (manifest.value("status", std::string{}) != "manifest-ready" ||
        manifest.value("sha256_deferred", true) || !measured.is_array() ||
        measured.size() != paths.size() || !roots.is_array() ||
        roots.size() != paths.size() ||
        manifest.at("bytes_total") != batch_bytes ||
        manifest.at("manifest_sha256") !=
            naim::ComputeSha256Hex(BuildManifestCanonicalText(
                measured.get<std::vector<nlohmann::json>>())))
      throw std::runtime_error(
          "Storage did not return a complete checked manifest.");
    std::set<std::size_t> seen;
    for (const auto &file : measured) {
      const auto index = file.at("root_index").get<std::size_t>();
      if (index >= paths.size() || !seen.insert(index).second ||
          file.at("source_path") != paths[index] ||
          file.at("relative_path") !=
              fs::path(paths[index]).filename().string() ||
          file.at("size_bytes") != files[begin + index].size_bytes ||
          file.at("sha256") != files[begin + index].sha256 ||
          roots.at(index).at("root_index") != index ||
          roots.at(index).at("source_path") != paths[index] ||
          roots.at(index).at("kind") != "file")
        throw std::runtime_error(
            "A canonical storage file changed. Workspace files were retained.");
    }
    check();
    done += batch_bytes;
    PublishAssignmentProgress(
        backend, assignment_id, "verifying-workspace-storage",
        "Checking saved workspace files",
        "Checked " + std::to_string(end) + " of " +
            std::to_string(files.size()) + " files on " + source_node + ".",
        total ? 5 + static_cast<int>(90.0 * done / total) : 95,
        "training-artifact", node_name, done, total);
    begin = end;
  }
}

bool HostdBootstrapModelSupport::UploadStorageArtifact(
    const std::string &source_path, const std::string &target_node,
    const std::string &relative_path, const std::string &node_name,
    HostdBackend *backend, const std::optional<int> &assignment_id,
    const StorageUploadOptions &options, std::string *failure_reason) const {
  if (!backend || !fs::is_regular_file(source_path)) return false;
  const auto size = transfer_support_.FileSizeIfExists(source_path);
  if (!size.has_value())
    return false;
  try {
    const auto check_control = [&] {
      if (options.may_continue && !options.may_continue())
        throw std::runtime_error(
            "Storage publication was stopped. Local results are retained.");
    };
    check_control();
    // Checked manifests pin the bytes. The storage receiver verifies this hash.
    const auto sha256 = options.expected_sha256.empty()
                            ? naim::ComputeFileSha256Hex(source_path)
                            : options.expected_sha256;
    if (sha256.size() != 64 ||
        !std::all_of(sha256.begin(), sha256.end(),
                     [](unsigned char c) { return std::isxdigit(c); }))
      throw std::runtime_error("Storage publication needs a SHA-256 checksum.");
    const nlohmann::json ticket =
        backend->RequestFileUploadTicket(node_name, target_node, relative_path,
                                         sha256, *size, options.if_missing, assignment_id.value_or(0));
    if (ticket.value("status", std::string{}) != "issued") {
      if (failure_reason) *failure_reason = ticket.value("message", std::string("upload ticket unavailable"));
      PublishAssignmentProgress(
          backend,
          assignment_id,
          "writeback-pending",
          "Storage writeback pending",
          "Artifact storage upload is pending: " +
              ticket.value("message", std::string("upload ticket unavailable")),
          92,
          std::string("training-artifact"),
          node_name);
      return false;
    }
    const std::string endpoint = ticket.value("target_endpoint", std::string{});
    const std::string ticket_id = ticket.value("ticket_id", std::string{});
    const PeerHttpResponse start = SendPeerHttpRequestWithRetries(
        endpoint,
        "/peer/v1/files/upload-start",
        nlohmann::json{{"ticket_id", ticket_id}},
        // An existing immutable file is fully hashed before reuse, just as it
        // is at upload completion. Use the same bounded verification timeout.
        "peer upload start request", PeerFinalizeTimeoutSeconds());
    const auto start_json = nlohmann::json::parse(start.body, nullptr, false);
    if (!start_json.is_discarded() &&
        start_json.value("status", std::string{}) == "already_exists") {
      return true;
    }
    const auto resumed = start_json.value("next_offset", std::uintmax_t{0});
    if (resumed > *size)
      throw std::runtime_error(
          "The retained upload offset exceeds the source size.");
    std::ifstream input(source_path, std::ios::binary);
    if (!input.is_open()) {
      return false;
    }
    std::vector<char> buffer(4 * 1024 * 1024);
    std::uintmax_t offset = resumed;
    input.seekg(static_cast<std::streamoff>(resumed));
    auto next_progress = std::chrono::steady_clock::now();
    while (input.good()) {
      if (std::chrono::steady_clock::now() >= next_progress)
        check_control();
      input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const auto count = input.gcount();
      if (count <= 0) {
        break;
      }
      const std::string body(buffer.data(), static_cast<std::size_t>(count));
      RetryPeerRequest("peer upload chunk request", [&] {
        return SendPeerHttpRawRequest(
          endpoint,
          "/peer/v1/files/upload-chunk",
          body,
          "application/octet-stream",
          {
              {"X-Naim-Ticket-Id", ticket_id},
              {"X-Naim-Offset", std::to_string(offset)},
          });
      });
      offset += static_cast<std::uintmax_t>(count);
      if (offset != *size && std::chrono::steady_clock::now() < next_progress) continue;
      next_progress = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      PublishAssignmentProgress(
          backend,
          assignment_id,
          "writeback-artifact",
          "Writing artifact to storage",
          "Uploading artifact to storage node " + target_node + ".",
          std::clamp(86 + static_cast<int>((static_cast<double>(offset) / *size) * 10.0), 86, 96),
          std::string("training-artifact"),
          node_name,
          offset,
          *size);
    }
    if (offset != *size || !input.eof())
      throw std::runtime_error(
          "The publication source changed or could not be read.");
    check_control();
    const PeerHttpResponse complete = SendPeerHttpRequestWithRetries(
        endpoint,
        "/peer/v1/files/upload-complete",
        nlohmann::json{{"ticket_id", ticket_id}},
        "peer upload complete request", PeerFinalizeTimeoutSeconds());
    const auto complete_json = nlohmann::json::parse(complete.body, nullptr, false);
    return !complete_json.is_discarded() &&
           (complete_json.value("status", std::string{}) == "completed" ||
            complete_json.value("status", std::string{}) == "already_exists");
  } catch (const std::exception& error) {
    if (failure_reason) *failure_reason = error.what();
    PublishAssignmentProgress(backend, assignment_id, "writeback-pending", "Storage upload pending",
        error.what(), 92, "training-artifact", node_name);
    return false;
  }
}

bool HostdBootstrapModelSupport::TryWriteBackPreparedModel(
    const naim::DesiredState& state,
    const std::string& node_name,
    const naim::BootstrapModelSpec& bootstrap_model,
    const std::string& prepared_path,
    const std::optional<std::string>& prepared_sha256,
    const std::optional<std::uintmax_t>& prepared_size,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (!bootstrap_model.writeback_enabled || backend == nullptr) {
    return false;
  }
  const std::string target_node =
      bootstrap_model.writeback_target_node_name.value_or(
          bootstrap_model.source_node_name.value_or(""));
  if (target_node.empty() || target_node == node_name) {
    return false;
  }
  if (ShouldSkipRedundantPreparedWriteback(bootstrap_model, target_node)) {
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "writeback-skipped",
        "Storage writeback skipped",
        "Prepared model matches the source storage artifact; no duplicate upload is needed.",
        96,
        state.plane_name,
        node_name,
        prepared_size,
        prepared_size);
    return true;
  }
  try {
    const std::string sha256 = prepared_sha256.value_or(std::string{});
    const auto size = prepared_size.has_value()
                          ? prepared_size
                          : transfer_support_.FileSizeIfExists(prepared_path);
    if (sha256.empty() || !size.has_value() || *size == 0) {
      PublishAssignmentProgress(
          backend,
          assignment_id,
          "writeback-pending",
          "Storage writeback pending",
          "Prepared model is running locally; storage writeback is waiting for artifact metadata.",
          92,
          state.plane_name,
          node_name);
      return false;
    }
    const auto relative_path = storage::PreparedUploadPath(
        bootstrap_model, fs::path(prepared_path).filename().string());
    return UploadStorageArtifact(
        prepared_path, target_node, relative_path, node_name, backend,
        assignment_id,
        StorageUploadOptions{.if_missing =
                                 bootstrap_model.writeback_if_missing});
  } catch (const std::exception& error) {
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "writeback-pending",
        "Storage writeback pending",
        std::string("Prepared model is running locally; storage writeback failed: ") +
            error.what(),
        92,
        state.plane_name,
        node_name);
    return false;
  }
}

bool HostdBootstrapModelSupport::ShouldSkipRedundantPreparedWriteback(
    const naim::BootstrapModelSpec& bootstrap_model,
    const std::string& target_node) const {
  if (bootstrap_model.materialization_mode != "prepare_on_worker" ||
      !bootstrap_model.source_node_name.has_value() ||
      *bootstrap_model.source_node_name != target_node ||
      bootstrap_model.source_paths.size() != 1 ||
      !bootstrap_model.source_urls.empty() ||
      bootstrap_model.source_url.has_value()) {
    return false;
  }

  const std::string source_format =
      NormalizeLowercase(bootstrap_model.source_format.value_or(""));
  const std::string desired_output_format = NormalizeLowercase(
      bootstrap_model.desired_output_format.value_or("gguf"));
  if (source_format == "model-directory" &&
      desired_output_format == "model-directory") {
    return true;
  }
  if (source_format != "gguf") {
    return false;
  }

  const std::string quantization =
      bootstrap_model.quantization.value_or("base").empty()
          ? std::string("base")
          : bootstrap_model.quantization.value_or("base");
  const bool source_quantization_matches =
      quantization != "base" &&
      NormalizeLowercase(bootstrap_model.source_quantization.value_or("")) ==
          NormalizeLowercase(quantization);
  const bool should_quantize = quantization != "base" && !source_quantization_matches;
  if (should_quantize) {
    return false;
  }

  const fs::path source_path(bootstrap_model.source_paths.front());
  return EndsWithIgnoreCase(source_path.filename().string(), ".gguf");
}

bool HostdBootstrapModelSupport::TryUseSharedBootstrapFromOtherNode(
    const naim::DesiredState& state,
    const std::string& node_name,
    const std::vector<HostdBootstrapModelArtifact>& artifacts,
    const std::string& target_path,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  const std::string bootstrap_owner_node = artifact_support_.SharedModelBootstrapOwnerNode(state);
  const bool shared_bootstrap_owned_elsewhere =
      bootstrap_owner_node != node_name &&
      std::any_of(
          artifacts.begin(),
          artifacts.end(),
          [](const HostdBootstrapModelArtifact& artifact) {
            return artifact.local_path.has_value() && !artifact.local_path->empty();
          });
  if (!shared_bootstrap_owned_elsewhere) {
    return false;
  }

  for (int attempt = 0; attempt < 300; ++attempt) {
    if (HostdBootstrapModelArtifactSupport::LooksLikeRecognizedModelDirectory(target_path) ||
        fs::exists(target_path)) {
      active_model_support_.PrepareBootstrapActiveModel(state, node_name, target_path);
      return true;
    }
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "waiting-for-model",
        "Waiting for shared model",
        "Waiting for " + bootstrap_owner_node +
            " to finish copying the shared model into the plane disk.",
        18,
        state.plane_name,
        node_name);
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }

  throw std::runtime_error(
      "timed out waiting for shared model bootstrap on node '" + bootstrap_owner_node + "'");
}

std::optional<std::uintmax_t> HostdBootstrapModelSupport::ExpectedArtifactSize(
    const HostdBootstrapModelArtifact& artifact) const {
  if (artifact.local_path.has_value() && !artifact.local_path->empty()) {
    return transfer_support_.FileSizeIfExists(*artifact.local_path);
  }
  if (artifact.source_url.has_value() && !artifact.source_url->empty()) {
    return transfer_support_.ProbeContentLength(*artifact.source_url);
  }
  return std::nullopt;
}

bool HostdBootstrapModelSupport::IsArtifactAlreadyPresent(
    const HostdBootstrapModelArtifact& artifact) const {
  if (!fs::exists(artifact.target_host_path)) {
    return false;
  }

  const auto target_size = transfer_support_.FileSizeIfExists(artifact.target_host_path);
  if (artifact.local_path.has_value() && !artifact.local_path->empty()) {
    const auto source_size = transfer_support_.FileSizeIfExists(*artifact.local_path);
    const bool source_is_directory = fs::is_directory(*artifact.local_path);
    const bool target_has_model_root =
        !source_is_directory ||
        HostdBootstrapModelArtifactSupport::LooksLikeRecognizedModelDirectory(
            artifact.target_host_path);
    return source_size.has_value() && target_size.has_value() &&
           *source_size == *target_size && target_has_model_root;
  }
  if (artifact.source_url.has_value() && !artifact.source_url->empty()) {
    const auto remote_size = transfer_support_.ProbeContentLength(*artifact.source_url);
    return remote_size.has_value() && target_size.has_value() && *remote_size == *target_size;
  }
  return fs::exists(artifact.target_host_path);
}

std::optional<std::uintmax_t> HostdBootstrapModelSupport::ComputeAggregateExpectedSize(
    const std::vector<HostdBootstrapModelArtifact>& artifacts,
    bool& already_present) const {
  already_present = !artifacts.empty();
  std::optional<std::uintmax_t> aggregate_total = std::uintmax_t{0};
  for (const auto& artifact : artifacts) {
    if (!IsArtifactAlreadyPresent(artifact)) {
      already_present = false;
    }
    const auto expected_size = ExpectedArtifactSize(artifact);
    if (!expected_size.has_value()) {
      aggregate_total = std::nullopt;
    } else if (aggregate_total.has_value()) {
      *aggregate_total += *expected_size;
    }
  }
  return aggregate_total;
}

void HostdBootstrapModelSupport::AcquireArtifactsIfNeeded(
    const naim::DesiredState& state,
    const std::string& node_name,
    const std::vector<HostdBootstrapModelArtifact>& artifacts,
    const std::optional<std::uintmax_t>& aggregate_total,
    bool already_present,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (already_present) {
    return;
  }

  std::uintmax_t aggregate_prefix = 0;
  for (std::size_t index = 0; index < artifacts.size(); ++index) {
    const auto& artifact = artifacts[index];
    std::optional<std::uintmax_t> artifact_size =
        transfer_support_.FileSizeIfExists(artifact.target_host_path);
    if (artifact.local_path.has_value() && !artifact.local_path->empty()) {
      if (!IsArtifactAlreadyPresent(artifact)) {
        transfer_support_.CopyFileWithProgress(
            *artifact.local_path,
            artifact.target_host_path,
            backend,
            assignment_id,
            state.plane_name,
            node_name,
            index,
            artifacts.size(),
            aggregate_prefix,
            aggregate_total);
        artifact_size = transfer_support_.FileSizeIfExists(artifact.target_host_path);
      }
    } else if (artifact.source_url.has_value() && !artifact.source_url->empty()) {
      if (!IsArtifactAlreadyPresent(artifact)) {
        transfer_support_.DownloadFileWithProgress(
            *artifact.source_url,
            artifact.target_host_path,
            backend,
            assignment_id,
            state.plane_name,
            node_name,
            index,
            artifacts.size(),
            aggregate_prefix,
            aggregate_total);
        artifact_size = transfer_support_.FileSizeIfExists(artifact.target_host_path);
      }
    }
    if (artifact_size.has_value()) {
      aggregate_prefix += *artifact_size;
    }
  }
}

void HostdBootstrapModelSupport::VerifyBootstrapChecksumIfNeeded(
    const naim::DesiredState& state,
    const std::string& node_name,
    const naim::BootstrapModelSpec& bootstrap_model,
    const std::vector<HostdBootstrapModelArtifact>& artifacts,
    const std::string& target_path,
    bool already_present,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (!bootstrap_model.sha256.has_value()) {
    return;
  }
  if (artifacts.size() > 1) {
    throw std::runtime_error(
        "bootstrap_model.sha256 is not supported with multipart bootstrap_model.source_urls");
  }
  if (fs::is_directory(target_path)) {
    throw std::runtime_error(
        "bootstrap_model.sha256 is not supported for directory-based bootstrap models");
  }

  PublishAssignmentProgress(
      backend,
      assignment_id,
      "verifying-model",
      "Verifying model",
      already_present ? "Checking the existing shared-disk model checksum."
                      : "Verifying the model checksum in the shared disk.",
      already_present ? 68 : 72,
      state.plane_name,
      node_name);
  if (!transfer_support_.CheckFileSha256Hex(target_path, *bootstrap_model.sha256)) {
    throw std::runtime_error("bootstrap model checksum mismatch for " + target_path);
  }
}

bool HostdBootstrapModelSupport::HasBootstrapSource(
    const naim::BootstrapModelSpec& bootstrap_model) {
  return (bootstrap_model.local_path.has_value() && !bootstrap_model.local_path->empty()) ||
         (bootstrap_model.source_url.has_value() && !bootstrap_model.source_url->empty()) ||
         !bootstrap_model.source_urls.empty();
}

std::optional<std::string> HostdBootstrapModelSupport::PreparedModelSeed(
    const DesiredState& state, const std::string& node_name) const {
  return active_model_support_.PreparedModelSeed(state, node_name);
}

void HostdBootstrapModelSupport::BootstrapPlaneModelIfNeeded(
    const naim::DesiredState& state,
    const std::string& node_name,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  active_model_support_.ClearPreparedModelSeed(state, node_name);
  const bool needs_model = std::any_of(
      state.instances.begin(), state.instances.end(), [&](const auto& instance) {
        return instance.node_name == node_name &&
               (instance.role == naim::InstanceRole::Infer ||
                instance.role == naim::InstanceRole::Worker);
      });
  if (!needs_model) {
    return;
  }

  const auto& shared_disk = artifact_support_.RequirePlaneSharedDiskForNode(state, node_name);
  if (!fs::exists(shared_disk.host_path)) {
    throw std::runtime_error(
        "plane shared disk path does not exist after ensure-disk: " + shared_disk.host_path);
  }

  PublishAssignmentProgress(
      backend,
      assignment_id,
      "ensuring-shared-disk",
      "Ensuring shared disk",
      "Plane shared disk is mounted and ready for model/bootstrap data.",
      12,
      state.plane_name,
      node_name);

  if (!state.bootstrap_model.has_value()) {
    return;
  }

  const auto& bootstrap_model = *state.bootstrap_model;
  if (TryPrepareWorkerBootstrapModel(
          state,
          node_name,
          bootstrap_model,
          backend,
          assignment_id)) {
    return;
  }
  if (TryUseReferenceBootstrapModel(
          state,
          node_name,
          bootstrap_model,
          backend,
          assignment_id)) {
    return;
  }

  const std::string target_path = artifact_support_.TargetPath(state, node_name);
  const auto artifacts = artifact_support_.BuildArtifacts(state, node_name);
  if (TryAcquireControllerRelayedBootstrapModel(
          state,
          node_name,
          bootstrap_model,
          target_path,
          true,
          backend,
          assignment_id)) {
    return;
  }
  if (TryUseSharedBootstrapFromOtherNode(
          state,
          node_name,
          artifacts,
          target_path,
          backend,
          assignment_id)) {
    return;
  }

  bool already_present = false;
  const auto aggregate_total = ComputeAggregateExpectedSize(artifacts, already_present);
  if (already_present) {
    VerifyBootstrapChecksumIfNeeded(
        state,
        node_name,
        bootstrap_model,
        artifacts,
        target_path,
        true,
        backend,
        assignment_id);
  }

  AcquireArtifactsIfNeeded(
      state,
      node_name,
      artifacts,
      aggregate_total,
      already_present,
      backend,
      assignment_id);
  VerifyBootstrapChecksumIfNeeded(
      state,
      node_name,
      bootstrap_model,
      artifacts,
      target_path,
      false,
      backend,
      assignment_id);

  if (!HasBootstrapSource(bootstrap_model) && !fs::exists(target_path)) {
    return;
  }

  PublishAssignmentProgress(
      backend,
      assignment_id,
      "activating-model",
      "Activating model",
      "Writing active-model.json for infer and worker runtime.",
      80,
      state.plane_name,
      node_name);
  active_model_support_.PrepareBootstrapActiveModel(state, node_name, target_path);
}

}  // namespace naim::hostd
