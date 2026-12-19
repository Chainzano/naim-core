#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "naim/core/platform_compat.h"
#include "naim/text/json_depth.h"

namespace naim::core {

class ActiveConnectionLimiter final {
public:
  explicit ActiveConnectionLimiter(std::size_t limit) : limit_(limit) {}

  bool TryAcquire() {
    const std::size_t previous = active_.fetch_add(1);
    if (previous < limit_) {
      return true;
    }
    active_.fetch_sub(1);
    return false;
  }

  void Release() { active_.fetch_sub(1); }
  std::size_t active() const { return active_.load(); }
  std::size_t limit() const { return limit_; }

private:
  std::size_t limit_;
  std::atomic<std::size_t> active_{0};
};

class ActiveConnectionScope final {
public:
  explicit ActiveConnectionScope(ActiveConnectionLimiter *limiter)
      : limiter_(limiter) {}
  ~ActiveConnectionScope() {
    if (limiter_ != nullptr) {
      limiter_->Release();
    }
  }

  ActiveConnectionScope(const ActiveConnectionScope &) = delete;
  ActiveConnectionScope &operator=(const ActiveConnectionScope &) = delete;

private:
  ActiveConnectionLimiter *limiter_;
};

struct BoundedHttpReadLimits {
  std::size_t max_header_bytes = 64 * 1024;
  std::size_t max_request_bytes = 64 * 1024 * 1024;
  std::chrono::milliseconds idle_timeout = std::chrono::seconds(15);
  int poll_interval_ms = 250;
  // Zero retains the caller's existing idle-only policy. Public relay
  // listeners also set an absolute limit to reject slow trickle requests.
  std::chrono::milliseconds total_timeout{0};
};

enum class BoundedHttpReadStatus {
  complete,
  empty,
  incomplete,
  header_too_large,
  request_too_large,
  timed_out,
  invalid_request,
  socket_error,
};

struct BoundedHttpReadResult {
  BoundedHttpReadStatus status = BoundedHttpReadStatus::empty;
  std::string request_data;
  std::string message;
};

inline int BoundedHttpReadStatusCode(const BoundedHttpReadStatus status) {
  switch (status) {
  case BoundedHttpReadStatus::timed_out:
    return 408;
  case BoundedHttpReadStatus::request_too_large:
    return 413;
  case BoundedHttpReadStatus::header_too_large:
    return 431;
  case BoundedHttpReadStatus::incomplete:
  case BoundedHttpReadStatus::invalid_request:
    return 400;
  case BoundedHttpReadStatus::complete:
  case BoundedHttpReadStatus::empty:
  case BoundedHttpReadStatus::socket_error:
    return 0;
  }
  return 0;
}

using ExpectedHttpRequestBytes =
    std::function<std::size_t(const std::string &request_data)>;
using HttpHeadersReceived = std::function<bool(
    naim::platform::SocketHandle, const std::string &request_data)>;

inline BoundedHttpReadResult
ReadBoundedHttpRequest(const naim::platform::SocketHandle client_fd,
                       const BoundedHttpReadLimits &limits,
                       const ExpectedHttpRequestBytes &expected_bytes_resolver,
                       const HttpHeadersReceived &headers_received = {}) {
  BoundedHttpReadResult result;
  std::size_t expected_request_bytes = 0;
  bool headers_handled = false;
  auto last_progress = std::chrono::steady_clock::now();
  const auto started_at = last_progress;
  std::string request_data;
  request_data.reserve(8192);
  char buffer[8192];

  while (true) {
    if (limits.total_timeout.count() > 0 &&
        std::chrono::steady_clock::now() - started_at >= limits.total_timeout) {
      result.status = BoundedHttpReadStatus::timed_out;
      result.message = "request total read time exceeded";
      return result;
    }
    naim::platform::PollFd client_state{};
    client_state.fd = client_fd;
    client_state.events = POLLIN | POLLERR | POLLHUP;
    const int poll_result =
        naim::platform::Poll(&client_state, 1, limits.poll_interval_ms);
    if (poll_result < 0) {
      if (naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      result.status = BoundedHttpReadStatus::socket_error;
      result.message = naim::platform::LastSocketErrorMessage();
      return result;
    }
    if (poll_result == 0) {
      if (std::chrono::steady_clock::now() - last_progress >=
          limits.idle_timeout) {
        result.status = BoundedHttpReadStatus::timed_out;
        result.message = "request read timed out";
        return result;
      }
      continue;
    }
    if ((client_state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
        (client_state.revents & POLLIN) == 0) {
      result.status = request_data.empty() ? BoundedHttpReadStatus::empty
                                           : BoundedHttpReadStatus::incomplete;
      result.request_data = std::move(request_data);
      result.message = "incomplete HTTP request";
      return result;
    }

    const ssize_t read_count = naim::platform::ReceiveSocket(client_fd, buffer, sizeof(buffer), 0);
    if (read_count <= 0) {
      result.status = request_data.empty() ? BoundedHttpReadStatus::empty
                                           : BoundedHttpReadStatus::incomplete;
      result.request_data = std::move(request_data);
      result.message = "incomplete HTTP request";
      return result;
    }
    last_progress = std::chrono::steady_clock::now();
    request_data.append(buffer, static_cast<std::size_t>(read_count));

    const std::size_t headers_end = request_data.find("\r\n\r\n");
    if (headers_end == std::string::npos) {
      if (request_data.size() > limits.max_header_bytes) {
        result.status = BoundedHttpReadStatus::header_too_large;
        result.message = "request headers are too large";
        return result;
      }
      continue;
    }
    if (headers_end + 4 > limits.max_header_bytes) {
      result.status = BoundedHttpReadStatus::header_too_large;
      result.message = "request headers are too large";
      return result;
    }

    if (!headers_handled) {
      headers_handled = true;
      if (headers_received && !headers_received(client_fd, request_data)) {
        result.status = BoundedHttpReadStatus::socket_error;
        result.message = "failed to acknowledge request headers";
        return result;
      }
    }

    if (expected_request_bytes == 0) {
      try {
        expected_request_bytes = expected_bytes_resolver(request_data);
      } catch (const std::exception &error) {
        result.status = BoundedHttpReadStatus::invalid_request;
        result.message = error.what();
        return result;
      }
      if (expected_request_bytes < headers_end + 4) {
        result.status = BoundedHttpReadStatus::invalid_request;
        result.message = "invalid request length";
        return result;
      }
      if (expected_request_bytes > limits.max_request_bytes) {
        result.status = BoundedHttpReadStatus::request_too_large;
        result.message = "request body is too large";
        return result;
      }
    }

    if (expected_request_bytes != 0 &&
        request_data.size() >= expected_request_bytes) {
      request_data.resize(expected_request_bytes);
      if (JsonDepth::IsTooDeep(
              std::string_view(request_data).substr(headers_end + 4))) {
        result.status = BoundedHttpReadStatus::invalid_request;
        result.message = "The request body has more than " +
                         std::to_string(JsonDepth::kMaxLevels) +
                         " levels of objects and arrays.";
        return result;
      }
      result.status = BoundedHttpReadStatus::complete;
      result.request_data = std::move(request_data);
      return result;
    }
  }
}

} // namespace naim::core
