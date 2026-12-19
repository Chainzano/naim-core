#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "naim/http/controller_network_manager.h"

namespace naim::controller {

// The listening sockets of a server.
class ListenSockets final {
 public:
  using SocketHandle = ControllerNetworkManager::SocketHandle;

  struct Client {
    SocketHandle handle;
    std::string remote_address;
    // The address of this server that the client used.
    std::string listen_host;
  };

  // Opens one socket for each address. Throws when one of them is not possible.
  ListenSockets(std::vector<std::string> hosts, int port);
  ~ListenSockets();
  ListenSockets(const ListenSockets&) = delete;
  ListenSockets& operator=(const ListenSockets&) = delete;

  // Waits for the next client. Without a client the result is empty, after `time`
  // or after a short wait for an error that can end. Throws when a socket cannot
  // work again. A series of errors writes one line to the log.
  std::optional<Client> Accept(std::chrono::milliseconds time);
  // In the order of the addresses.
  SocketHandle HandleOf(std::size_t index) const { return sockets_.at(index).fd; }

 private:
  void Close();
  // The socket has an error and no client.
  static bool HasError(const naim::platform::PollFd& socket);
  static std::string TakeError(SocketHandle socket);
  void WaitAfterError(const std::string& error);

  std::vector<std::string> hosts_;
  std::vector<naim::platform::PollFd> sockets_;
  bool fails_ = false;
};

}  // namespace naim::controller
