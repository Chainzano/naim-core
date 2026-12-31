#include "naim/host/app/hostd_runtime_http_proxy.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

#if !defined(_WIN32)
#include <sys/time.h>
#endif

#include "naim/core/platform_compat.h"
#include "naim/core/runtime_http_policy.h"
#include "naim/security/operator_service_token_reader.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::hostd {

namespace {

// A skill run gets at most the call deadline of the program (limits.timeout_ms)
// plus its start. The request carries the package files and the journal.
constexpr int kSkillRunnerResponseTimeoutSeconds = 60;
constexpr std::size_t kSkillRunnerBodyLimit = 8 * 1024 * 1024;

int RuntimeProxyTimeoutSeconds(HostdRuntimeProxyPolicy policy,
                               const std::string& method) {
  if (policy == HostdRuntimeProxyPolicy::SkillRunner) {
    return kSkillRunnerResponseTimeoutSeconds;
  }
  if (policy == HostdRuntimeProxyPolicy::WebGateway) {
    return static_cast<int>(naim::core::WebGatewayResponseTimeout(method).count());
  }
  if (policy == HostdRuntimeProxyPolicy::VoiceMaker) {
    return 120;
  }
  // The office event stream holds a request for at most 25 seconds.
  if (policy == HostdRuntimeProxyPolicy::Office) {
    return 35;
  }
  if (policy == HostdRuntimeProxyPolicy::Voice) {
    return 90;
  }
  if (policy == HostdRuntimeProxyPolicy::Runtime) {
    return 90;
  }
  return static_cast<int>(naim::core::kRuntimeResponseTimeout.count());
}

void ApplySocketTimeouts(
    naim::platform::SocketHandle fd,
    HostdRuntimeProxyPolicy policy,
    const std::string& method) {
  const int timeout_seconds = RuntimeProxyTimeoutSeconds(policy, method);
#if defined(_WIN32)
  const DWORD timeout_ms = static_cast<DWORD>(timeout_seconds * 1000);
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

}  // namespace

HostdRuntimeHttpProxy::HostdRuntimeHttpProxy(std::string knowledge_token_file)
    : knowledge_token_file_(std::move(knowledge_token_file)) {}

std::map<std::string, std::string> HostdRuntimeHttpProxy::ParseProxyHeaders(
    const nlohmann::json& headers_json) const {
  std::map<std::string, std::string> headers;
  if (!headers_json.is_array()) {
    return headers;
  }
  for (const auto& item : headers_json) {
    if (!item.is_array() || item.size() != 2 || !item[0].is_string() ||
        !item[1].is_string()) {
      continue;
    }
    const std::string key = item[0].get<std::string>();
    const std::string lowered_key = LowercaseAscii(key);
    if (lowered_key == "host" || lowered_key == "content-length" ||
        lowered_key == "connection") {
      continue;
    }
    headers[key] = item[1].get<std::string>();
  }
  return headers;
}

std::map<std::string, std::string> HostdRuntimeHttpProxy::WithPlaneRuntimeToken(
    std::map<std::string, std::string> headers,
    const std::optional<naim::DesiredState>& local_state,
    naim::InstanceRole role) {
  const std::string environment(role == naim::InstanceRole::SkillRunner
                                    ? naim::kSkillRunnerTokenEnvironment
                                    : naim::kPlaneRuntimeTokenEnvironment);
  std::erase_if(headers, [](const auto& header) {
    return LowercaseAscii(header.first) == "authorization";
  });
  if (local_state.has_value()) {
    for (const auto& instance : local_state->instances) {
      if (instance.role != role) continue;
      const auto token = instance.environment.find(environment);
      if (token != instance.environment.end() && !token->second.empty()) {
        headers["Authorization"] = "Bearer " + token->second;
        return headers;
      }
    }
  }
  throw std::runtime_error("the runtime proxy has no token: the " +
                           std::string(naim::ToString(role)) + " " +
                           std::string(naim::core::kRuntimeTargetNotApplied));
}

HostdRuntimeHttpResponse HostdRuntimeHttpProxy::Send(
    const std::string& host, int port, const std::string& method,
    const std::string& path, const std::string& body,
    const std::map<std::string, std::string>& headers,
    HostdRuntimeProxyPolicy policy,
    const std::function<void(std::string_view)>& on_chunk,
    const std::string& authenticated_plane) const {
  const std::string proxy_label = PolicyLabel(policy);
  if (!IsLoopbackRuntimeHost(host)) {
    throw std::runtime_error(proxy_label + " target host must be loopback");
  }
  if (port <= 0) {
    throw std::runtime_error(proxy_label + " target port is invalid");
  }
  if (!IsAllowedProxyPath(policy, method, path)) {
    throw std::runtime_error(proxy_label + " rejected unsupported path: " +
                             path.substr(0, path.find('?')));
  }
  if (policy == HostdRuntimeProxyPolicy::SkillRunner &&
      body.size() > kSkillRunnerBodyLimit) {
    throw std::runtime_error(proxy_label + " request body exceeds its byte limit");
  }

  const std::string private_service_token = policy == HostdRuntimeProxyPolicy::KnowledgeVault
      ? naim::security::OperatorServiceTokenReader{}.Knowledge(knowledge_token_file_)
      : policy == HostdRuntimeProxyPolicy::VoiceMaker
          ? naim::security::OperatorServiceTokenReader{}.VoiceForPlane(authenticated_plane) : std::string{};

  naim::platform::EnsureSocketsInitialized();
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* results = nullptr;
  const std::string port_text = std::to_string(port);
  const int lookup = getaddrinfo(host.c_str(), port_text.c_str(), &hints, &results);
  if (lookup != 0) {
    throw std::runtime_error(
        "failed to resolve " + proxy_label + " target: " + std::string(gai_strerror(lookup)));
  }

  naim::platform::SocketHandle fd = naim::platform::kInvalidSocket;
  for (addrinfo* candidate = results; candidate != nullptr; candidate = candidate->ai_next) {
    fd = socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (!naim::platform::IsSocketValid(fd)) {
      continue;
    }
    if (connect(fd, candidate->ai_addr, static_cast<socklen_t>(candidate->ai_addrlen)) == 0) {
      break;
    }
    naim::platform::CloseSocket(fd);
    fd = naim::platform::kInvalidSocket;
  }
  freeaddrinfo(results);
  if (!naim::platform::IsSocketValid(fd)) {
    throw std::runtime_error("failed to connect to " + proxy_label + " target");
  }
  ApplySocketTimeouts(fd, policy, method);

  std::ostringstream request;
  request << method << " " << path << " HTTP/1.1\r\n";
  request << "Host: " << host << ":" << port << "\r\n";
  request << "Connection: close\r\n";
  for (const auto& [key, value] : headers) {
    const auto lowered = LowercaseAscii(key);
    if (lowered != "x-naim-knowledge-service-token" &&
        !(policy == HostdRuntimeProxyPolicy::VoiceMaker &&
          (lowered == "authorization" || lowered == "x-naim-session-token" || lowered == "cookie"))) {
      request << key << ": " << value << "\r\n";
    }
  }
  if (policy == HostdRuntimeProxyPolicy::KnowledgeVault) {
    // Do not store the private runtime token in assignment JSON or take it from a caller.
    request << "x-naim-knowledge-service-token: "
            << private_service_token << "\r\n";
  }
  if (policy == HostdRuntimeProxyPolicy::VoiceMaker) {
    request << "Authorization: Bearer " << private_service_token << "\r\n";
  }
  if (!body.empty()) {
    if (headers.find("Content-Type") == headers.end() &&
        headers.find("content-type") == headers.end()) {
      request << "Content-Type: application/json\r\n";
    }
    request << "Content-Length: " << body.size() << "\r\n";
  }
  request << "\r\n";
  request << body;

  struct SocketGuard {
    naim::platform::SocketHandle fd;
    ~SocketGuard() { naim::platform::CloseSocket(fd); }
  } guard{fd};
  const std::string request_text = request.str();
  const char* data = request_text.c_str();
  std::size_t remaining = request_text.size();
  while (remaining > 0) {
    const ssize_t written = naim::platform::SendSocket(fd, data, remaining);
    if (written <= 0) {
      const std::string error = naim::platform::LastSocketErrorMessage();
      throw std::runtime_error("failed to write " + proxy_label + " request: " + error);
    }
    data += written;
    remaining -= static_cast<std::size_t>(written);
  }

  std::string response_text;
  std::array<char, 8192> buffer{};
  while (true) {
    const ssize_t read_count = naim::platform::ReceiveSocket(fd, buffer.data(), buffer.size(), 0);
    if (read_count < 0) {
      const std::string error = naim::platform::LastSocketErrorMessage();
      throw std::runtime_error("failed to read " + proxy_label + " response: " + error);
    }
    if (read_count == 0) {
      break;
    }
    if (on_chunk &&
        response_text.size() + static_cast<std::size_t>(read_count) >
            4 * 1024 * 1024)
      throw std::runtime_error("runtime HTTP stream exceeds its byte limit");
    response_text.append(buffer.data(), static_cast<std::size_t>(read_count));
    if (on_chunk)
      on_chunk(std::string_view(buffer.data(),
                                static_cast<std::size_t>(read_count)));
  }

  return ParseHttpResponse(response_text);
}

std::string HostdRuntimeHttpProxy::TrimAscii(std::string value) {
  const auto begin = std::find_if(
      value.begin(),
      value.end(),
      [](unsigned char ch) { return std::isspace(ch) == 0; });
  const auto end = std::find_if(
      value.rbegin(),
      value.rend(),
      [](unsigned char ch) { return std::isspace(ch) == 0; }).base();
  if (begin >= end) {
    return {};
  }
  return std::string(begin, end);
}

std::string HostdRuntimeHttpProxy::LowercaseAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

bool HostdRuntimeHttpProxy::IsLoopbackRuntimeHost(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

bool HostdRuntimeHttpProxy::IsAllowedRuntimeProxyPath(
    const std::string& method,
    const std::string& path) {
  const std::string route = path.substr(0, path.find('?'));
  if (method == "GET" && route == "/health") {
    return true;
  }
  if (method == "GET" && route.rfind("/v1/models", 0) == 0) {
    return true;
  }
  if (method == "POST" && route.rfind("/v1/chat/completions", 0) == 0) {
    return true;
  }
  return false;
}

bool HostdRuntimeHttpProxy::IsAllowedProxyPath(
    HostdRuntimeProxyPolicy policy,
    const std::string& method,
    const std::string& path) {
  const std::string route = path.substr(0, path.find('?'));
  if (policy == HostdRuntimeProxyPolicy::Skills) {
    if (method == "GET" && route == "/health") {
      return true;
    }
    // The skills replica changes only through /v1/sync from the controller.
    if (route == "/v1/skills" && method == "GET") {
      return true;
    }
    if (route == "/v1/skills/resolve" && method == "POST") {
      return true;
    }
    if (route == "/v1/sync" && method == "POST") {
      return true;
    }
    if (route.rfind("/v1/skills/", 0) == 0 && method == "GET") {
      return true;
    }
    return false;
  }
  if (policy == HostdRuntimeProxyPolicy::KnowledgeVault) {
    if (method == "GET" && route == "/health") {
      return true;
    }
    if ((method == "GET" || method == "POST" || method == "PUT" ||
         method == "DELETE") &&
        route.rfind("/v1/", 0) == 0) {
      return true;
    }
    return false;
  }
  if (policy == HostdRuntimeProxyPolicy::WebGateway) {
    if (method == "GET" && route == "/health") {
      return true;
    }
    if (route == "/v1/webgateway" && (method == "GET" || method == "POST")) {
      return true;
    }
    if (route.rfind("/v1/webgateway/", 0) == 0 &&
        (method == "GET" || method == "POST" || method == "PUT" ||
         method == "PATCH" || method == "DELETE")) {
      return true;
    }
    return false;
  }
  if (policy == HostdRuntimeProxyPolicy::Voice) {
    if (method == "GET" && route == "/health") {
      return true;
    }
    if (method == "POST" &&
        (route == "/v1/transcribe" || route == "/v1/transcribe/pcm" ||
         route == "/api/asr/transcribe")) {
      return true;
    }
    return false;
  }
  if (policy == HostdRuntimeProxyPolicy::VoiceMaker) {
    if (method == "GET" &&
        (route == "/health" || route == "/v1/status" ||
         route == "/v1/audio/voices")) {
      return true;
    }
    if (method == "POST" &&
        (route == "/v1/audio/speech" || route == "/v1/audio/alignment" ||
         route == "/v1/audio/voices")) {
      return true;
    }
    return false;
  }
  if (policy == HostdRuntimeProxyPolicy::SkillRunner) {
    // hostd adds the Authorization header itself (WithPlaneRuntimeToken).
    return (method == "GET" && route == "/v1/health") ||
           (method == "POST" &&
            (route == "/v1/run" || route == "/v1/check" || route == "/v1/test"));
  }
  if (policy == HostdRuntimeProxyPolicy::Office) {
    // hostd adds the Authorization header itself (WithPlaneRuntimeToken).
    if (method == "GET" && route == "/health") {
      return true;
    }
    return (method == "GET" || method == "POST") &&
           (route == "/v1/office" || route.rfind("/v1/office/", 0) == 0);
  }
  if (policy == HostdRuntimeProxyPolicy::App) {
    if (method == "GET" && route == "/health") {
      return true;
    }
    if (method == "GET" &&
        (route == "/.well-known/maglev-service.json" ||
         route == "/v1/discovery/model" ||
         route == "/v1/discovery/capabilities" ||
         route == "/v1/discovery/nodes")) {
      return true;
    }
    if (method == "POST" && path == "/v1/images/generations") {
      return true;
    }
    if (method == "POST" && route == "/v1/discovery/announce") {
      return true;
    }
    return false;
  }
  return IsAllowedRuntimeProxyPath(method, path);
}

std::string HostdRuntimeHttpProxy::PolicyLabel(HostdRuntimeProxyPolicy policy) {
  if (policy == HostdRuntimeProxyPolicy::Skills) {
    return "skills-runtime-http";
  }
  if (policy == HostdRuntimeProxyPolicy::KnowledgeVault) {
    return "knowledge-vault-http";
  }
  if (policy == HostdRuntimeProxyPolicy::WebGateway) {
    return "webgateway-runtime-http";
  }
  if (policy == HostdRuntimeProxyPolicy::Voice) {
    return "voice-listener-runtime-http";
  }
  if (policy == HostdRuntimeProxyPolicy::VoiceMaker) {
    return "voice-maker-runtime-http";
  }
  if (policy == HostdRuntimeProxyPolicy::App) {
    return "app-runtime-http";
  }
  if (policy == HostdRuntimeProxyPolicy::SkillRunner) {
    return "skill-runner-http";
  }
  if (policy == HostdRuntimeProxyPolicy::Office) {
    return "office-runtime-http";
  }
  return "runtime-direct-http";
}

bool HostdRuntimeHttpProxy::HeaderValueContainsChunkedTransfer(
    const std::string& value) {
  return LowercaseAscii(value).find("chunked") != std::string::npos;
}

std::string HostdRuntimeHttpProxy::DecodeCompleteChunkedBody(
    const std::string& encoded) {
  std::string decoded;
  std::size_t offset = 0;
  while (true) {
    const std::size_t line_end = encoded.find("\r\n", offset);
    if (line_end == std::string::npos) {
      throw std::runtime_error("incomplete HTTP chunk size");
    }
    std::string chunk_size_text = encoded.substr(offset, line_end - offset);
    const std::size_t extensions = chunk_size_text.find(';');
    if (extensions != std::string::npos) {
      chunk_size_text = chunk_size_text.substr(0, extensions);
    }
    chunk_size_text = TrimAscii(chunk_size_text);
    if (chunk_size_text.empty()) {
      throw std::runtime_error("empty HTTP chunk size");
    }

    std::size_t parsed = 0;
    std::size_t chunk_size = 0;
    try {
      const unsigned long long value = std::stoull(chunk_size_text, &parsed, 16);
      if (parsed != chunk_size_text.size() ||
          value > std::numeric_limits<std::size_t>::max()) {
        throw std::runtime_error("invalid");
      }
      chunk_size = static_cast<std::size_t>(value);
    } catch (const std::exception&) {
      throw std::runtime_error(
          "invalid HTTP chunk size '" + chunk_size_text + "'");
    }

    const std::size_t chunk_begin = line_end + 2;
    if (chunk_size == 0) {
      if (encoded.size() < chunk_begin + 2) {
        throw std::runtime_error("incomplete final HTTP chunk");
      }
      return decoded;
    }
    if (encoded.size() < chunk_begin + chunk_size + 2) {
      throw std::runtime_error("incomplete HTTP chunk body");
    }
    if (encoded.compare(chunk_begin + chunk_size, 2, "\r\n") != 0) {
      throw std::runtime_error("invalid HTTP chunk terminator");
    }
    decoded.append(encoded, chunk_begin, chunk_size);
    offset = chunk_begin + chunk_size + 2;
  }
}

HostdRuntimeHttpResponse HostdRuntimeHttpProxy::ParseHttpResponse(
    const std::string& response_text) {
  HostdRuntimeHttpResponse response;
  const std::size_t headers_end = response_text.find("\r\n\r\n");
  const std::string header_text =
      headers_end == std::string::npos ? response_text : response_text.substr(0, headers_end);
  response.body =
      headers_end == std::string::npos ? std::string{} : response_text.substr(headers_end + 4);

  const std::size_t line_end = header_text.find("\r\n");
  const std::string first_line =
      line_end == std::string::npos ? header_text : header_text.substr(0, line_end);
  std::stringstream stream(first_line);
  std::string http_version;
  stream >> http_version >> response.status_code;

  std::size_t offset = line_end == std::string::npos ? header_text.size() : line_end + 2;
  while (offset < header_text.size()) {
    const std::size_t next = header_text.find("\r\n", offset);
    const std::string line = header_text.substr(
        offset,
        next == std::string::npos ? std::string::npos : next - offset);
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      const std::string key = LowercaseAscii(TrimAscii(line.substr(0, colon)));
      const std::string value = TrimAscii(line.substr(colon + 1));
      response.headers[key] = value;
      if (key == "content-type") {
        response.content_type = value;
      }
    }
    if (next == std::string::npos) {
      break;
    }
    offset = next + 2;
  }
  const auto transfer_encoding = response.headers.find("transfer-encoding");
  if (transfer_encoding != response.headers.end() &&
      HeaderValueContainsChunkedTransfer(transfer_encoding->second)) {
    response.body = DecodeCompleteChunkedBody(response.body);
    response.headers.erase("transfer-encoding");
    response.headers.erase("content-length");
  }
  return response;
}

}  // namespace naim::hostd
