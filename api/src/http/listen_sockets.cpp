#include "naim/api/http/listen_sockets.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>
#include <syncstream>
#include <system_error>
#include <thread>
#include <utility>

namespace naim::controller {
namespace {

constexpr std::chrono::milliseconds kRetryTime{100};

}  // namespace

ListenSockets::ListenSockets(std::vector<std::string> hosts, const int port)
    : hosts_(std::move(hosts)) {
  try {
    for (const auto& host : hosts_) {
      naim::platform::PollFd socket{};
      socket.fd = ControllerNetworkManager::CreateListenSocket(host, port);
      socket.events = POLLIN;
      sockets_.push_back(socket);
    }
  } catch (...) {
    Close();
    throw;
  }
}

ListenSockets::~ListenSockets() { Close(); }

void ListenSockets::Close() {
  for (const auto& socket : sockets_) {
    ControllerNetworkManager::CloseSocket(socket.fd);
  }
}

std::optional<ListenSockets::Client> ListenSockets::Accept(const std::chrono::milliseconds time) {
  if (naim::platform::Poll(sockets_.data(), sockets_.size(), static_cast<int>(time.count())) < 0) {
    if (naim::platform::LastSocketErrorWasInterrupted()) {
      return std::nullopt;
    }
    throw std::runtime_error("poll failed: " + ControllerNetworkManager::SocketErrorMessage());
  }
  if (std::ranges::any_of(sockets_,
                          [](const auto& item) { return (item.revents & POLLNVAL) != 0; })) {
    throw std::runtime_error("a listening socket is not open");
  }
  const auto ready = std::ranges::find_if(
      sockets_, [](const auto& item) { return (item.revents & POLLIN) != 0; });
  if (ready == sockets_.end()) {
    if (const auto broken = std::ranges::find_if(sockets_, HasError); broken != sockets_.end()) {
      WaitAfterError(TakeError(broken->fd));
    }
    return std::nullopt;
  }
  sockaddr_in address{};
  socklen_t address_size = sizeof(address);
  const SocketHandle client =
      accept(ready->fd, reinterpret_cast<sockaddr*>(&address), &address_size);
  if (!naim::platform::IsSocketValid(client)) {
    if (naim::platform::LastSocketErrorWasInterrupted()) {
      return std::nullopt;
    }
    const bool permanent = naim::platform::LastAcceptErrorWasPermanent();
    const auto error = ControllerNetworkManager::SocketErrorMessage();
    if (permanent) {
      throw std::runtime_error("accept failed: " + error);
    }
    WaitAfterError(error);
    return std::nullopt;
  }
  fails_ = false;
  std::array<char, INET_ADDRSTRLEN> text{};
  const char* remote = inet_ntop(AF_INET, &address.sin_addr, text.data(), text.size());
  return Client{client, remote == nullptr ? "" : remote, hosts_[ready - sockets_.begin()]};
}

bool ListenSockets::HasError(const naim::platform::PollFd& socket) {
  return (socket.revents & (POLLERR | POLLHUP)) != 0;
}

std::string ListenSockets::TakeError(const SocketHandle socket) {
  int error = 0;
  socklen_t size = sizeof(error);
  if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) != 0) {
    return ControllerNetworkManager::SocketErrorMessage();
  }
  return error == 0 ? "the listening socket does not listen"
                    : std::system_category().message(error);
}

void ListenSockets::WaitAfterError(const std::string& error) {
  if (!fails_) {
    std::osyncstream(std::clog) << "controller_accept_failure error=" << error << '\n';
  }
  fails_ = true;
  std::this_thread::sleep_for(kRetryTime);
}

}  // namespace naim::controller
