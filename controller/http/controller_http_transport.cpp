#include "http/controller_http_transport.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>

// The complete response is already buffered under its caller's existing policy.
// Do not add the library's unrelated default trailer limits at this decode step.
#define CPPHTTPLIB_HEADER_MAX_LENGTH (std::numeric_limits<std::size_t>::max())
#define CPPHTTPLIB_HEADER_MAX_COUNT (std::numeric_limits<std::size_t>::max())
#include <httplib.h>

#include "http/scoped_interaction_client_cancellation.h"
#include "infra/controller_network_manager.h"
#include "naim/core/platform_compat.h"

namespace {

using SocketHandle = naim::platform::SocketHandle;
using ControllerNetworkManager = naim::controller::ControllerNetworkManager;
constexpr int kHttpConnectTimeoutMs = 3000;

int SocketSendFlags() {
#if defined(MSG_NOSIGNAL)
  return MSG_NOSIGNAL;
#else
  return 0;
#endif
}

std::string TrimCopy(const std::string& value) {
  std::size_t start = 0;
  while (start < value.size() &&
         std::isspace(static_cast<unsigned char>(value[start])) != 0) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(start, end - start);
}

std::string LowercaseCopy(const std::string& value) {
  std::string lowered;
  lowered.reserve(value.size());
  for (unsigned char ch : value) {
    lowered.push_back(static_cast<char>(std::tolower(ch)));
  }
  return lowered;
}

SocketHandle ConnectHttpTarget(
    const naim::controller::ControllerEndpointTarget& target) {
  naim::platform::EnsureSocketsInitialized();

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* results = nullptr;
  const std::string port_text = std::to_string(target.port);
  const int lookup =
      getaddrinfo(target.host.c_str(), port_text.c_str(), &hints, &results);
  if (lookup != 0) {
    throw ControllerTransportError(
        "failed to resolve controller target '" + target.raw +
        "': " + gai_strerror(lookup));
  }

  SocketHandle fd = naim::platform::kInvalidSocket;
  for (addrinfo* candidate = results; candidate != nullptr;
       candidate = candidate->ai_next) {
    fd = socket(
        candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (!naim::platform::IsSocketValid(fd)) {
      continue;
    }
    if (!naim::platform::SetSocketNonBlocking(fd, true)) {
      ControllerNetworkManager::CloseSocket(fd);
      fd = naim::platform::kInvalidSocket;
      continue;
    }
    const int connected = connect(fd, candidate->ai_addr, candidate->ai_addrlen);
    bool ready = connected == 0;
    if (!ready && naim::platform::ConnectIsInProgress()) {
      naim::platform::PollFd poll_fd{};
      poll_fd.fd = fd;
      poll_fd.events = POLLOUT;
      if (naim::platform::Poll(&poll_fd, 1, kHttpConnectTimeoutMs) > 0) {
        int socket_error = 0;
#if defined(_WIN32)
        int error_size = sizeof(socket_error);
#else
        socklen_t error_size = sizeof(socket_error);
#endif
        ready = getsockopt(fd, SOL_SOCKET, SO_ERROR,
                           reinterpret_cast<char*>(&socket_error), &error_size) == 0 &&
                socket_error == 0;
      }
    }
    if (ready && naim::platform::SetSocketNonBlocking(fd, false)) {
      break;
    }
    ControllerNetworkManager::CloseSocket(fd);
    fd = naim::platform::kInvalidSocket;
  }
  freeaddrinfo(results);
  if (!naim::platform::IsSocketValid(fd)) {
    throw ControllerTransportError(
        "failed to connect to controller target '" + target.raw + "'");
  }
  return fd;
}

}  // namespace

namespace naim::controller {

InteractionUpstreamHttpError::InteractionUpstreamHttpError(
    int status_code, std::string response_body)
    : std::runtime_error("upstream interaction request failed with status " +
                         std::to_string(status_code)),
      status_code_(status_code >= 400 && status_code < 500 ? status_code : 503),
      code_(status_code_ == 503 ? "upstream_unavailable"
                                : "upstream_request_failed"),
      user_message_(status_code_ == 503
                        ? "upstream interaction service is unavailable"
                        : "upstream interaction request was rejected"),
      retryable_(status_code_ >= 500),
      details_(nlohmann::json::object()) {
  const auto payload = nlohmann::json::parse(response_body, nullptr, false);
  if (!payload.is_object()) {
    return;
  }
  const auto read_string = [](const nlohmann::json& object,
                              const char* key) -> std::optional<std::string> {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
      return std::nullopt;
    }
    return it->get<std::string>();
  };
  const auto read_bool = [](const nlohmann::json& object,
                            const char* key) -> std::optional<bool> {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean()) {
      return std::nullopt;
    }
    return it->get<bool>();
  };
  const auto is_safe_identifier = [](const std::string& value,
                                     std::size_t max_size) {
    return !value.empty() && value.size() <= max_size &&
           std::all_of(value.begin(), value.end(), [](unsigned char ch) {
             return (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
                    ch == '.';
           });
  };
  const auto read_error_code = [&](const nlohmann::json& object,
                                   const char* key) {
    const auto value = read_string(object, key);
    if (value && is_safe_identifier(*value, 96)) {
      code_ = *value;
    }
  };
  if (payload.contains("error") && payload.at("error").is_string()) {
    read_error_code(payload, "error");
  } else if (payload.contains("error") && payload.at("error").is_object()) {
    const auto& error = payload.at("error");
    read_error_code(error, "code");
    if (const auto retryable = read_bool(error, "retryable")) {
      retryable_ = *retryable;
    }
  }
  if (const auto retryable = read_bool(payload, "retryable")) {
    retryable_ = *retryable;
  }
  if (code_ == "webgateway_request_blocked") {
    user_message_ = "WebGateway policy blocked this browsing request";
  } else if (code_ == "webgateway_required_unavailable") {
    user_message_ = "Required WebGateway evidence is unavailable";
  }

  if (payload.contains("error") && payload.at("error").is_object()) {
    const auto& error = payload.at("error");
    if (error.contains("details") && error.at("details").is_object()) {
      const auto& details = error.at("details");
      for (const auto* field : {"prompt_tokens", "max_prompt_tokens",
                                "max_model_len", "max_tokens"})
        if (details.contains(field) && details.at(field).is_number_integer() &&
            details.at(field).get<std::int64_t>() >= 0)
          details_[field] = details.at(field);
    }
  }

  const auto copy_webgateway_evidence = [&](const nlohmann::json& source) {
    if (!source.is_object()) {
      return;
    }
    nlohmann::json evidence = nlohmann::json::object();
    constexpr std::array<const char*, 6> kStringFields = {
        "mode", "mode_source", "session_backend",
        "decision", "reason", "lookup_state"};
    constexpr std::array<const char*, 9> kBoolFields = {
        "plane_enabled", "ready", "rendered_browser_enabled",
        "rendered_browser_ready", "login_enabled", "toggle_only",
        "lookup_attempted", "lookup_required", "evidence_attached"};
    for (const char* key : kStringFields) {
      if (const auto value = read_string(source, key);
          value && is_safe_identifier(*value, 128)) {
        evidence[key] = *value;
      }
    }
    for (const char* key : kBoolFields) {
      if (const auto value = read_bool(source, key)) {
        evidence[key] = *value;
      }
    }
    if (!evidence.empty()) {
      details_["webgateway"] = std::move(evidence);
    }
  };
  if (payload.contains("error") && payload.at("error").is_object()) {
    const auto& error = payload.at("error");
    if (error.contains("details") && error.at("details").is_object() &&
        error.at("details").contains("webgateway")) {
      copy_webgateway_evidence(error.at("details").at("webgateway"));
    }
  }
  if (payload.contains("webgateway")) {
    copy_webgateway_evidence(payload.at("webgateway"));
  }
}

int InteractionUpstreamHttpError::status_code() const noexcept {
  return status_code_;
}

const std::string& InteractionUpstreamHttpError::code() const noexcept {
  return code_;
}

const std::string& InteractionUpstreamHttpError::user_message() const noexcept {
  return user_message_;
}

bool InteractionUpstreamHttpError::retryable() const noexcept {
  return retryable_;
}

const nlohmann::json& InteractionUpstreamHttpError::details() const noexcept {
  return details_;
}

}  // namespace naim::controller

naim::controller::ControllerEndpointTarget ParseControllerEndpointTarget(
    const std::string& raw_target) {
  std::string target = TrimCopy(raw_target);
  if (target.empty()) {
    throw std::runtime_error("empty controller target");
  }

  naim::controller::ControllerEndpointTarget parsed;
  parsed.raw = target;
  if (target.rfind("http://", 0) == 0) {
    target = target.substr(7);
  } else if (target.rfind("https://", 0) == 0) {
    throw std::runtime_error("https controller targets are not supported yet");
  }

  const std::size_t slash = target.find('/');
  if (slash != std::string::npos) {
    parsed.base_path = target.substr(slash);
    target = target.substr(0, slash);
    if (parsed.base_path == "/") {
      parsed.base_path.clear();
    }
  }

  const std::size_t colon = target.rfind(':');
  if (colon != std::string::npos) {
    parsed.host = target.substr(0, colon);
    parsed.port = std::stoi(target.substr(colon + 1));
  } else {
    parsed.host = target;
  }
  if (parsed.host.empty()) {
    throw std::runtime_error("invalid controller target '" + raw_target + "'");
  }
  return parsed;
}

HttpResponse ParseHttpResponse(const std::string& response_text) {
  HttpResponse response;
  const std::size_t headers_end = response_text.find("\r\n\r\n");
  const std::string header_text =
      headers_end == std::string::npos ? response_text
                                       : response_text.substr(0, headers_end);
  response.body = headers_end == std::string::npos
                      ? std::string{}
                      : response_text.substr(headers_end + 4);

  const std::size_t line_end = header_text.find("\r\n");
  const std::string first_line =
      line_end == std::string::npos ? header_text
                                    : header_text.substr(0, line_end);
  std::stringstream stream(first_line);
  std::string http_version;
  stream >> http_version >> response.status_code;

  std::size_t offset =
      line_end == std::string::npos ? header_text.size() : line_end + 2;
  while (offset < header_text.size()) {
    const std::size_t next = header_text.find("\r\n", offset);
    const std::string line = header_text.substr(
        offset,
        next == std::string::npos ? std::string::npos : next - offset);
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      const std::string key = LowercaseCopy(TrimCopy(line.substr(0, colon)));
      const std::string value = TrimCopy(line.substr(colon + 1));
      if (key == "x-naim-context-mode" && response.headers.contains(key))
        throw ControllerTransportError("duplicate inference context acknowledgement");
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
  return response;
}

std::optional<std::string> FindHttpHeaderValue(
    const std::string& header_text,
    const std::string& header_name) {
  const std::size_t line_end = header_text.find("\r\n");
  std::size_t offset =
      line_end == std::string::npos ? header_text.size() : line_end + 2;
  while (offset < header_text.size()) {
    const std::size_t next = header_text.find("\r\n", offset);
    const std::string line = header_text.substr(
        offset,
        next == std::string::npos ? std::string::npos : next - offset);
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      const std::string key = LowercaseCopy(TrimCopy(line.substr(0, colon)));
      if (key == LowercaseCopy(header_name)) {
        return TrimCopy(line.substr(colon + 1));
      }
    }
    if (next == std::string::npos) {
      break;
    }
    offset = next + 2;
  }
  return std::nullopt;
}

HttpResponse SendControllerHttpRequest(
    const naim::controller::ControllerEndpointTarget& target,
    const std::string& method,
    const std::string& path_and_query,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms) {
  const bool cancellation = ScopedInteractionClientCancellation::Active();
  return SendControllerHttpRequest(target, method, path_and_query, body, headers,
      timeout_ms > 0 ? timeout_ms : (cancellation ? 185000 : 0),
      ControllerHttpBufferPolicy{cancellation, 0});
}

HttpResponse SendControllerHttpRequest(
    const naim::controller::ControllerEndpointTarget& target,
    const std::string& method, const std::string& path_and_query,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms, const ControllerHttpBufferPolicy& policy) {
  const SocketHandle fd = ConnectHttpTarget(target);
  struct SocketOwner {
    SocketHandle fd;
    ~SocketOwner() {
      if (naim::platform::IsSocketValid(fd)) ControllerNetworkManager::CloseSocket(fd);
    }
  } owner{fd};
  const bool bounded = policy.check_client_cancellation || policy.max_response_bytes > 0;
  const auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 30000);
  if (bounded && !naim::platform::SetSocketNonBlocking(fd, true))
    throw ControllerTransportError("failed to configure bounded HTTP transport");
  const auto wait_for = [&](short events) {
    if (!bounded) return;
    while (true) {
      if (policy.check_client_cancellation) ScopedInteractionClientCancellation::Check();
      if (std::chrono::steady_clock::now() >= deadline)
        throw ControllerTransportError("bounded HTTP request deadline exceeded");
      naim::platform::PollFd ready{};
      ready.fd = fd;
      ready.events = events;
      const auto result = naim::platform::Poll(&ready, 1, 25);
      if (result < 0 && naim::platform::LastSocketErrorWasInterrupted()) continue;
      if (result < 0) throw ControllerTransportError("bounded HTTP transport poll failed");
      if (result > 0) return;
    }
  };

  if (timeout_ms > 0) {
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(timeout_ms);
#else
    timeval timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
#endif
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0) {
      throw ControllerTransportError("failed to set local HTTP request timeout");
    }
  }

  const std::string request_path = target.base_path + path_and_query;
  std::ostringstream request;
  request << method << " " << request_path << " HTTP/1.1\r\n";
  request << "Host: " << target.host << ":" << target.port << "\r\n";
  request << "Connection: close\r\n";
  for (const auto& [key, value] : headers) {
    request << key << ": " << value << "\r\n";
  }
  if (!body.empty()) {
    if (std::none_of(
            headers.begin(),
            headers.end(),
            [](const auto& header) {
              return LowercaseCopy(header.first) == "content-type";
            })) {
      request << "Content-Type: application/json\r\n";
    }
    request << "Content-Length: " << body.size() << "\r\n";
  }
  request << "\r\n";
  request << body;

  const std::string request_text = request.str();
  const char* data = request_text.c_str();
  std::size_t remaining = request_text.size();
  while (remaining > 0) {
    wait_for(POLLOUT);
    const ssize_t written = naim::platform::SendSocket(fd, data, remaining, SocketSendFlags());
    if (written < 0 && bounded && (naim::platform::ConnectIsInProgress() ||
                                  naim::platform::LastSocketErrorWasInterrupted())) continue;
    if (written <= 0) {
      const std::string error = ControllerNetworkManager::SocketErrorMessage();
      throw ControllerTransportError("failed to write HTTP request: " + error);
    }
    data += written;
    remaining -= static_cast<std::size_t>(written);
  }

  std::string response_text;
  std::array<char, 8192> buffer{};
  while (true) {
    wait_for(POLLIN);
    const ssize_t read_count = naim::platform::ReceiveSocket(fd, buffer.data(), buffer.size(), 0);
    if (read_count < 0 && bounded && (naim::platform::ConnectIsInProgress() ||
                                     naim::platform::LastSocketErrorWasInterrupted())) continue;
    if (read_count < 0) {
      const std::string error = ControllerNetworkManager::SocketErrorMessage();
      throw ControllerTransportError("failed to read HTTP response: " + error);
    }
    if (read_count == 0) {
      break;
    }
    response_text.append(buffer.data(), static_cast<std::size_t>(read_count));
    if (policy.max_response_bytes > 0 && response_text.size() > policy.max_response_bytes)
      throw ControllerTransportError("bounded HTTP response exceeded its size limit");
  }
  ControllerNetworkManager::CloseSocket(fd);
  owner.fd = naim::platform::kInvalidSocket;
  if (response_text.find("\r\n\r\n") == std::string::npos)
    throw ControllerTransportError("controller response ended before headers");
  auto response = ParseHttpResponse(response_text);
  const auto transfer = response.headers.find("transfer-encoding");
  if (transfer != response.headers.end() && LowercaseCopy(transfer->second).find("chunked") != std::string::npos) {
    // This path has a complete buffered response. Streaming header admission below
    // keeps its existing parser and receives no complete-body requirement.
    httplib::detail::BufferStream chunk_stream;
    chunk_stream.write(response.body.data(), response.body.size());
    httplib::Response decoded;
    for (const auto& [key, value] : response.headers) decoded.headers.emplace(key, value);
    // Observe ACK trailers for duplicate rejection, even if not declared by the peer.
    // Trailers never become response authority or supply a missing initial ACK.
    decoded.headers.erase("Trailer");
    decoded.headers.emplace("Trailer", "x-naim-context-mode");
    std::string body;
    const auto result = httplib::detail::read_content_chunked(chunk_stream, decoded, response.body.size(),
        [&](const char* data, std::size_t size, std::size_t, std::size_t) {
          body.append(data, size);
          return true;
        });
    char extra;
    if (result != httplib::detail::ReadContentResult::Success || chunk_stream.read(&extra, 1) != 0)
      throw ControllerTransportError("invalid complete chunked HTTP response");
    if (response.headers.contains("x-naim-context-mode") && decoded.trailers.count("x-naim-context-mode") != 0)
      throw ControllerTransportError("duplicate inference context acknowledgement");
    response.body = std::move(body);
    for (const auto* name : {"transfer-encoding", "content-length", "trailer", "connection", "keep-alive"})
      response.headers.erase(name);
  }
  return response;
}

naim::controller::InteractionStreamingUpstreamConnection
OpenInteractionStreamRequest(
    const naim::controller::ControllerEndpointTarget& target,
    const std::string& request_id,
    const std::string& body,
    const std::string& path_and_query,
    const std::vector<std::pair<std::string, std::string>>& headers) {
  auto fd = std::make_shared<SocketHandle>(ConnectHttpTarget(target));
  const auto close_transport = [fd]() {
    if (naim::platform::IsSocketValid(*fd)) {
      ControllerNetworkManager::ShutdownAndCloseSocket(*fd);
      *fd = naim::platform::kInvalidSocket;
    }
  };

  try {
    const std::string request_path = target.base_path + path_and_query;
    std::ostringstream upstream_request;
    upstream_request << "POST " << request_path << " HTTP/1.1\r\n";
    upstream_request << "Host: " << target.host << ":" << target.port << "\r\n";
    upstream_request << "Connection: close\r\n";
    upstream_request << "Accept: text/event-stream\r\n";
    upstream_request << "X-Naim-Request-Id: " << request_id << "\r\n";
    bool content_type_written = false;
    for (const auto& [key, value] : headers) {
      upstream_request << key << ": " << value << "\r\n";
      if (LowercaseCopy(key) == "content-type") {
        content_type_written = true;
      }
    }
    if (!content_type_written) {
      upstream_request << "Content-Type: application/json\r\n";
    }
    upstream_request << "Content-Length: " << body.size() << "\r\n\r\n";
    upstream_request << body;
    if (!ControllerNetworkManager::SendAll(*fd, upstream_request.str())) {
      throw ControllerTransportError("failed to write upstream interaction request");
    }

    std::string response_text;
    std::array<char, 8192> buffer{};
    std::size_t header_end = std::string::npos;
    HttpResponse upstream;
    for (;;) {
      header_end = response_text.find("\r\n\r\n");
      while (header_end == std::string::npos) {
        ScopedInteractionClientCancellation::WaitForRead(*fd);
        const ssize_t read_count = naim::platform::ReceiveSocket(*fd, buffer.data(), buffer.size(), 0);
        if (read_count <= 0)
          throw ControllerTransportError("upstream interaction response ended before headers");
        response_text.append(buffer.data(), static_cast<std::size_t>(read_count));
        header_end = response_text.find("\r\n\r\n");
      }
      upstream = ParseHttpResponse(response_text);
      if (upstream.status_code < 100 || upstream.status_code >= 200) break;
      if (upstream.status_code == 101)
        throw std::runtime_error("upstream interaction protocol switching is unsupported");
      // An interim response cannot acknowledge the final inference boundary.
      response_text.erase(0, header_end + 4);
    }
    const std::string header_text = response_text.substr(0, header_end);
    const bool chunked_transfer =
        FindHttpHeaderValue(header_text, "transfer-encoding").has_value() &&
        LowercaseCopy(*FindHttpHeaderValue(header_text, "transfer-encoding"))
                .find("chunked") != std::string::npos;
    if (upstream.status_code != 200 ||
        upstream.content_type.find("text/event-stream") == std::string::npos) {
      while (true) {
        ScopedInteractionClientCancellation::WaitForRead(*fd);
        const ssize_t read_count = naim::platform::ReceiveSocket(*fd, buffer.data(), buffer.size(), 0);
        if (read_count <= 0) {
          break;
        }
        response_text.append(
            buffer.data(), static_cast<std::size_t>(read_count));
      }
      upstream = ParseHttpResponse(response_text);
      throw naim::controller::InteractionUpstreamHttpError(
          upstream.status_code, upstream.body);
    }

    return naim::controller::InteractionStreamingUpstreamConnection{
        chunked_transfer,
        upstream.headers,
        std::move(upstream.body),
        [fd, close_transport]() -> std::string {
          try {
            std::array<char, 8192> buffer{};
            ScopedInteractionClientCancellation::WaitForRead(*fd);
            const ssize_t read_count =
                naim::platform::ReceiveSocket(*fd, buffer.data(), buffer.size(), 0);
            if (read_count <= 0) {
              return {};
            }
            return std::string(buffer.data(),
                               static_cast<std::size_t>(read_count));
          } catch (...) {
            close_transport();
            throw;
          }
        },
        close_transport,
    };
  } catch (...) {
    close_transport();
    throw;
  }
}
