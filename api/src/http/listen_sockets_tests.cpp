#include "naim/api/http/listen_sockets.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {

using naim::controller::ListenSockets;
using namespace std::chrono_literals;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("listen_sockets_tests: " + message);
  }
}

// Gives the socket another file. The number stays.
void Replace(int socket, int other) {
  Expect(other >= 0 && dup2(other, socket) == socket, "the socket is not replaced");
  close(other);
}

bool Fails(ListenSockets& sockets) {
  try {
    (void)sockets.Accept(1s);
  } catch (const std::runtime_error&) {
    return true;
  }
  return false;
}

void TestClient() {
  ListenSockets sockets({"127.0.0.1", "127.0.0.2"}, 0);
  Expect(!sockets.Accept(1ms), "there is a client before the connection");
  sockaddr_in address{};
  socklen_t size = sizeof(address);
  auto* name = reinterpret_cast<sockaddr*>(&address);
  Expect(getsockname(sockets.HandleOf(1), name, &size) == 0, "the socket has no address");
  const int caller = socket(AF_INET, SOCK_STREAM, 0);
  Expect(connect(caller, name, size) == 0, "no connection");
  const auto client = sockets.Accept(5s);
  Expect(client && client->remote_address == "127.0.0.1" && client->listen_host == "127.0.0.2",
         "wrong client");
  close(client->handle);
  close(caller);
}

void TestClosedSocket() {
  ListenSockets sockets({"127.0.0.1", "127.0.0.1"}, 0);
  close(sockets.HandleOf(1));
  Expect(Fails(sockets), "a closed socket does not end the server");
}

// This socket gives POLLHUP and no client, at once and each time.
void TestSocketWithoutListener() {
  ListenSockets sockets({"127.0.0.1"}, 0);
  Replace(sockets.HandleOf(0), socket(AF_INET, SOCK_STREAM, 0));
  std::ostringstream log;
  auto* before = std::clog.rdbuf(log.rdbuf());
  const auto start = std::chrono::steady_clock::now();
  const bool no_client = !sockets.Accept(10s) && !sockets.Accept(10s);
  const auto time = std::chrono::steady_clock::now() - start;
  std::clog.rdbuf(before);
  Expect(no_client && time >= 200ms && time < 10s, "there is no short wait after the error");
  const auto text = log.str();
  Expect(text.starts_with("controller_accept_failure error=") &&
             text.find('\n') == text.size() - 1,
         "a series of errors has not one line: " + text);
}

}  // namespace

int listen_sockets_tests() {
  TestClient();
  TestClosedSocket();
  TestSocketWithoutListener();
  std::cout << "ok: listen sockets\n";
  return 0;
}
