#pragma once

// Helpers of the suites that start a server on this computer. Only test sources
// include it.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

namespace naim::test {

// A new folder that goes away with the object.
class TemporaryFolder final {
 public:
  TemporaryFolder() {
    auto pattern = (std::filesystem::temp_directory_path() / "naim-server-tests-XXXXXX").string();
    if (mkdtemp(pattern.data()) == nullptr) {
      throw std::runtime_error("cannot make a temporary folder");
    }
    path_ = pattern;
  }
  ~TemporaryFolder() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TemporaryFolder(const TemporaryFolder&) = delete;
  TemporaryFolder& operator=(const TemporaryFolder&) = delete;

  const std::filesystem::path& Path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// A TCP socket for an address of this computer.
class LocalSocket final {
 public:
  LocalSocket() : fd_(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    if (fd_ < 0) {
      throw std::runtime_error("cannot make a socket");
    }
  }
  ~LocalSocket() { close(fd_); }
  LocalSocket(const LocalSocket&) = delete;
  LocalSocket& operator=(const LocalSocket&) = delete;

  // A port that no program uses now.
  static int FreePort() {
    const LocalSocket socket;
    auto address = Address(0);
    socklen_t size = sizeof(address);
    auto* generic = reinterpret_cast<sockaddr*>(&address);
    if (bind(socket.fd_, generic, size) != 0 || getsockname(socket.fd_, generic, &size) != 0) {
      throw std::runtime_error("no free port");
    }
    return ntohs(address.sin_port);
  }

  // Waits for a client that does not come, and gives the handle.
  int Listen() const {
    if (listen(fd_, 1) != 0) {
      throw std::runtime_error("the socket does not listen");
    }
    return fd_;
  }
  // false: no program listens.
  bool Connect(int port) const {
    const auto address = Address(port);
    return connect(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
  }
  void Send(std::string_view text) const {
    if (send(fd_, text.data(), text.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(text.size())) {
      throw std::runtime_error("cannot send to the server");
    }
  }
  // Reads until the server closes the connection.
  std::string ReadAll(std::chrono::milliseconds limit) const {
    std::string text;
    char buffer[4096];
    for (;;) {
      pollfd state{.fd = fd_, .events = POLLIN, .revents = 0};
      if (poll(&state, 1, static_cast<int>(limit.count())) <= 0) {
        throw std::runtime_error("the server does not close the connection");
      }
      const auto count = recv(fd_, buffer, sizeof(buffer), 0);
      if (count <= 0) {
        return text;
      }
      text.append(buffer, static_cast<std::size_t>(count));
    }
  }

 private:
  static sockaddr_in Address(int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    return address;
  }

  int fd_;
};

}  // namespace naim::test
