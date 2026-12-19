#include "naim/core/bounded_http_socket.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

void Require(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

#if !defined(_WIN32)
std::size_t ExpectedBytes(const std::string &request) {
  const std::size_t headers_end = request.find("\r\n\r\n");
  if (headers_end == std::string::npos) {
    return 0;
  }
  const std::string marker = "Content-Length: ";
  const std::size_t marker_pos = request.find(marker);
  const std::size_t body_bytes =
      marker_pos == std::string::npos
          ? 0
          : static_cast<std::size_t>(
                std::stoul(request.substr(marker_pos + marker.size())));
  return headers_end + 4 + body_bytes;
}

void TestCompleteRequest() {
  int sockets[2] = {-1, -1};
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "socketpair failed");
  const std::string request =
      "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\ntest";
  Require(send(sockets[0], request.data(), request.size(), 0) ==
              static_cast<ssize_t>(request.size()),
          "request send failed");
  const auto result = naim::core::ReadBoundedHttpRequest(
      sockets[1], naim::core::BoundedHttpReadLimits{}, ExpectedBytes);
  Require(result.status == naim::core::BoundedHttpReadStatus::complete,
          "complete request was rejected");
  Require(result.request_data == request, "complete request changed");
  naim::platform::CloseSocket(sockets[0]);
  naim::platform::CloseSocket(sockets[1]);
}

void TestJsonDepthLimit() {
  const auto read = [](const std::size_t levels) {
    int sockets[2] = {-1, -1};
    Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
            "socketpair failed");
    const std::string body =
        std::string(levels, '[') + std::string(levels, ']');
    const std::string request = "POST / HTTP/1.1\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\n\r\n" +
                                body;
    Require(send(sockets[0], request.data(), request.size(), 0) ==
                static_cast<ssize_t>(request.size()),
            "request send failed");
    const auto result = naim::core::ReadBoundedHttpRequest(
        sockets[1], naim::core::BoundedHttpReadLimits{}, ExpectedBytes);
    naim::platform::CloseSocket(sockets[0]);
    naim::platform::CloseSocket(sockets[1]);
    return result;
  };
  constexpr auto kMax = naim::JsonDepth::kMaxLevels;
  Require(read(kMax).status == naim::core::BoundedHttpReadStatus::complete,
          "a body at the depth limit was rejected");
  const auto refused = read(kMax + 1);
  Require(naim::core::BoundedHttpReadStatusCode(refused.status) == 400 &&
              refused.request_data.empty() && !refused.message.empty(),
          "a body above the depth limit was accepted");
}

void TestRequestLimit() {
  int sockets[2] = {-1, -1};
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "socketpair failed");
  const std::string request = "POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n";
  Require(send(sockets[0], request.data(), request.size(), 0) ==
              static_cast<ssize_t>(request.size()),
          "request send failed");
  auto limits = naim::core::BoundedHttpReadLimits{};
  limits.max_request_bytes = 64;
  const auto result =
      naim::core::ReadBoundedHttpRequest(sockets[1], limits, ExpectedBytes);
  Require(result.status == naim::core::BoundedHttpReadStatus::request_too_large,
          "oversized request was accepted");
  naim::platform::CloseSocket(sockets[0]);
  naim::platform::CloseSocket(sockets[1]);
}

void TestHeaderLimitWhenTerminatorArrivesInSameRead() {
  int sockets[2] = {-1, -1};
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "socketpair failed");
  const std::string request = "GET / HTTP/1.1\r\nX-Fill: 1234567890\r\n\r\n";
  Require(send(sockets[0], request.data(), request.size(), 0) ==
              static_cast<ssize_t>(request.size()),
          "request send failed");
  auto limits = naim::core::BoundedHttpReadLimits{};
  limits.max_header_bytes = 24;
  const auto result =
      naim::core::ReadBoundedHttpRequest(sockets[1], limits, ExpectedBytes);
  Require(result.status == naim::core::BoundedHttpReadStatus::header_too_large,
          "oversized complete header was accepted");
  naim::platform::CloseSocket(sockets[0]);
  naim::platform::CloseSocket(sockets[1]);
}

void TestRequestLengthOverflowIsRejected() {
  int sockets[2] = {-1, -1};
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "socketpair failed");
  const std::string request =
      "POST / HTTP/1.1\r\nContent-Length: 18446744073709551615\r\n\r\n";
  Require(send(sockets[0], request.data(), request.size(), 0) ==
              static_cast<ssize_t>(request.size()),
          "request send failed");
  const auto result = naim::core::ReadBoundedHttpRequest(
      sockets[1], naim::core::BoundedHttpReadLimits{}, ExpectedBytes);
  Require(result.status == naim::core::BoundedHttpReadStatus::invalid_request,
          "overflowed request length was accepted");
  naim::platform::CloseSocket(sockets[0]);
  naim::platform::CloseSocket(sockets[1]);
}

void TestIdleTimeout() {
  int sockets[2] = {-1, -1};
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "socketpair failed");
  auto limits = naim::core::BoundedHttpReadLimits{};
  limits.idle_timeout = std::chrono::milliseconds(30);
  limits.poll_interval_ms = 5;
  const auto result =
      naim::core::ReadBoundedHttpRequest(sockets[1], limits, ExpectedBytes);
  Require(result.status == naim::core::BoundedHttpReadStatus::timed_out,
          "idle request did not time out");
  naim::platform::CloseSocket(sockets[0]);
  naim::platform::CloseSocket(sockets[1]);
}

void TestTotalTimeoutWithProgress() {
  int sockets[2] = {-1, -1};
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "socketpair failed");
  std::atomic<bool> stopped{false};
  std::jthread sender([&] {
    while (!stopped) {
      (void)send(sockets[0], "x", 1, 0);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  auto limits = naim::core::BoundedHttpReadLimits{};
  limits.idle_timeout = std::chrono::seconds(1);
  limits.total_timeout = std::chrono::milliseconds(40);
  limits.poll_interval_ms = 5;
  const auto started = std::chrono::steady_clock::now();
  const auto result =
      naim::core::ReadBoundedHttpRequest(sockets[1], limits, ExpectedBytes);
  stopped = true;
  sender.join();
  naim::platform::CloseSocket(sockets[0]);
  naim::platform::CloseSocket(sockets[1]);
  Require(result.status == naim::core::BoundedHttpReadStatus::timed_out,
          "continuous input bypassed the absolute timeout");
  Require(std::chrono::steady_clock::now() - started < std::chrono::seconds(1),
          "absolute timeout fell back to the idle timeout");
}
#endif

void TestConnectionLimiter() {
  naim::core::ActiveConnectionLimiter limiter(2);
  Require(limiter.TryAcquire(), "first connection was rejected");
  Require(limiter.TryAcquire(), "second connection was rejected");
  Require(!limiter.TryAcquire(), "connection limit was not enforced");
  limiter.Release();
  Require(limiter.TryAcquire(), "released connection slot was not reusable");
  limiter.Release();
  limiter.Release();
  Require(limiter.active() == 0, "connection counter did not return to zero");
}

} // namespace

int bounded_http_socket_tests() {
  TestConnectionLimiter();
#if !defined(_WIN32)
  TestCompleteRequest();
  TestJsonDepthLimit();
  TestRequestLimit();
  TestHeaderLimitWhenTerminatorArrivesInSameRead();
  TestRequestLengthOverflowIsRejected();
  TestIdleTimeout();
  TestTotalTimeoutWithProgress();
#endif
  return 0;
}
