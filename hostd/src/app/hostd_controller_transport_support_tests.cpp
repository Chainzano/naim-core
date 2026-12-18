#include <chrono>
#include <exception>
#if !defined(_WIN32)
#include <csignal>
#include <pthread.h>
#endif
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "naim/host/app/hostd_controller_transport_support.h"
#include "naim/core/platform_compat.h"

namespace {

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class ScopedEnvironmentVariable final {
 public:
  ScopedEnvironmentVariable(std::string name, const std::string& value)
      : name_(std::move(name)) {
    if (const char* existing = std::getenv(name_.c_str()); existing != nullptr) {
      previous_value_ = existing;
    }
    Set(value);
  }

  ~ScopedEnvironmentVariable() {
    if (previous_value_.has_value()) {
      Set(*previous_value_);
      return;
    }
#if defined(_WIN32)
    _putenv_s(name_.c_str(), "");
#else
    unsetenv(name_.c_str());
#endif
  }

  ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
  ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) =
      delete;

 private:
  void Set(const std::string& value) const {
#if defined(_WIN32)
    if (_putenv_s(name_.c_str(), value.c_str()) != 0) {
      throw std::runtime_error("failed to set test environment variable");
    }
#else
    if (setenv(name_.c_str(), value.c_str(), 1) != 0) {
      throw std::runtime_error("failed to set test environment variable");
    }
#endif
  }

  std::string name_;
  std::optional<std::string> previous_value_;
};

void TestControllerResponseWaitIsBounded() {
  naim::platform::EnsureSocketsInitialized();
  const auto listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Expect(
      naim::platform::IsSocketValid(listener),
      "controller timeout test listener should open");

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  Expect(
      bind(
          listener,
          reinterpret_cast<const sockaddr*>(&address),
          sizeof(address)) == 0,
      "controller timeout test listener should bind");
#if defined(_WIN32)
  int address_length = sizeof(address);
#else
  socklen_t address_length = sizeof(address);
#endif
  Expect(
      getsockname(
          listener,
          reinterpret_cast<sockaddr*>(&address),
          &address_length) == 0,
      "controller timeout test should resolve its port");
  Expect(listen(listener, 1) == 0, "controller timeout test should listen");

  std::thread server([listener]() {
    const auto client = accept(listener, nullptr, nullptr);
    if (naim::platform::IsSocketValid(client)) {
      char request_buffer[1024]{};
      recv(client, request_buffer, sizeof(request_buffer), 0);
      std::this_thread::sleep_for(std::chrono::seconds(2));
      naim::platform::CloseSocket(client);
    }
    naim::platform::CloseSocket(listener);
  });

  const ScopedEnvironmentVariable timeout(
      "NAIM_HOSTD_CONTROLLER_HTTP_TIMEOUT_SECONDS",
      "1");
  const auto started_at = std::chrono::steady_clock::now();
  bool timed_out = false;
  try {
    naim::hostd::controller_transport_support::SendControllerJsonRequest(
        "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)),
        "GET",
        "/health",
        nlohmann::json{});
  } catch (const std::runtime_error& error) {
    timed_out = std::string(error.what()).find("failed to read HTTP response") !=
                std::string::npos;
  }
  const auto elapsed = std::chrono::steady_clock::now() - started_at;
  server.join();

  Expect(timed_out, "controller response wait should fail with a timeout");
  Expect(
      elapsed < std::chrono::seconds(2),
      "controller response wait should not block the hostd loop");
}

#if !defined(_WIN32)
void TestInterruptedControllerResponseKeepsConnection() {
  struct sigaction previous{}, handler{};
  handler.sa_handler = +[](int) {};
  sigemptyset(&handler.sa_mask);
  Expect(sigaction(SIGUSR1, &handler, &previous) == 0,
         "signal test handler should install");
  const auto listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  Expect(bind(listener, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0,
         "signal test listener should bind");
  socklen_t length = sizeof(address);
  Expect(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0 &&
             listen(listener, 1) == 0, "signal test listener should listen");
  const auto caller = pthread_self();
  std::thread server([listener, caller] {
    const auto client = accept(listener, nullptr, nullptr);
    if (naim::platform::IsSocketValid(client)) {
      char request[2048]{};
      naim::platform::ReceiveSocket(client, request, sizeof(request));
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      pthread_kill(caller, SIGUSR1);
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 11\r\nConnection: close\r\n\r\n{\"ok\":true}";
      naim::platform::SendSocket(client, response.data(), response.size(),
#if defined(MSG_NOSIGNAL)
                                 MSG_NOSIGNAL
#else
                                 0
#endif
      );
      naim::platform::CloseSocket(client);
    }
    naim::platform::CloseSocket(listener);
  });
  std::exception_ptr failure;
  nlohmann::json result;
  try {
    result = naim::hostd::controller_transport_support::SendControllerJsonRequest(
        "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)),
        "POST", "/claim-fixture", nlohmann::json{{"claim", true}});
  } catch (...) { failure = std::current_exception(); }
  server.join();
  sigaction(SIGUSR1, &previous, nullptr);
  if (failure) std::rethrow_exception(failure);
  Expect(result.at("ok") == true,
         "an interrupted response lost the original connection or response");
}
#endif

}  // namespace

int hostd_controller_transport_support_tests() {
  TestControllerResponseWaitIsBounded();
#if !defined(_WIN32)
  TestInterruptedControllerResponseKeepsConnection();
#endif
  std::cout << "hostd controller transport support tests passed\n";
  return 0;
}
