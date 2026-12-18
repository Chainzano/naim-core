#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/core/platform_compat.h"

namespace {

using naim::platform::SocketHandle;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// A TCP socket on a free loopback port.
class LoopbackSocket final {
 public:
  LoopbackSocket() : handle_(socket(AF_INET, SOCK_STREAM, 0)) {
    Expect(naim::platform::IsSocketValid(handle_), "the test socket opens");
    address_.sin_family = AF_INET;
    address_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Expect(bind(handle_, reinterpret_cast<const sockaddr*>(&address_), sizeof(address_)) == 0,
           "the test socket gets a port");
    socklen_t size = sizeof(address_);
    Expect(getsockname(handle_, reinterpret_cast<sockaddr*>(&address_), &size) == 0,
           "the test socket has an address");
  }
  ~LoopbackSocket() { naim::platform::CloseSocket(handle_); }
  LoopbackSocket(const LoopbackSocket&) = delete;
  LoopbackSocket& operator=(const LoopbackSocket&) = delete;

  void Listen() const { Expect(listen(handle_, 1) == 0, "the test socket listens"); }
  bool Connect(const LoopbackSocket& target) const {
    return connect(handle_, reinterpret_cast<const sockaddr*>(&target.address_),
                   sizeof(target.address_)) == 0;
  }
  SocketHandle handle() const { return handle_; }

 private:
  SocketHandle handle_;
  sockaddr_in address_{};
};

}  // namespace

int self_connection_tests() {
  naim::platform::EnsureSocketsInitialized();
  const LoopbackSocket server;
  server.Listen();
  const LoopbackSocket client;
  Expect(!naim::platform::IsSelfConnected(client.handle()),
         "a socket without a connection is not connected to itself");
  Expect(client.Connect(server), "the client connects to the server");
  Expect(!naim::platform::IsSelfConnected(client.handle()),
         "a connection to a server is not a self connection");
#if defined(__linux__)
  const LoopbackSocket self;
  Expect(self.Connect(self), "a connection to the own port succeeds");
  Expect(naim::platform::IsSelfConnected(self.handle()), "a self connection is found");
#endif
  std::cout << "ok: self-connection" << '\n';
  return 0;
}
