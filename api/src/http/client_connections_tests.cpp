#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/api/http/client_connections.h"
#include "naim/core/platform_compat.h"

namespace {

using naim::controller::ClientConnections;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("client_connections_tests: " + message);
  }
}

class SocketPair final {
 public:
  SocketPair() {
    Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets_.data()) == 0, "no sockets");
  }
  ~SocketPair() {
    if (Client() >= 0) close(Client());
    close(Peer());
  }
  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  int Client() const { return sockets_[0]; }
  int Peer() const { return sockets_[1]; }
  void ReleaseClient() { sockets_[0] = -1; }

 private:
  std::array<int, 2> sockets_{-1, -1};
};

struct StopConnections {
  ClientConnections& connections;
  std::vector<int> peers;

  ~StopConnections() {
    for (const int peer : peers) shutdown(peer, SHUT_RDWR);
    connections.Stop(std::chrono::milliseconds(0));
  }
};

// The text that the program writes to its log while the object lives.
class Log final {
 public:
  Log() : before_(std::clog.rdbuf(text_.rdbuf())) {}
  ~Log() { std::clog.rdbuf(before_); }
  Log(const Log&) = delete;
  Log& operator=(const Log&) = delete;
  std::string Text() const { return text_.str(); }

 private:
  std::ostringstream text_;
  std::streambuf* before_;
};

// The work throws: the program goes on, the connection ends, and no handle of
// the client stays open.
template <typename Error>
void TestFailedWork(const Error& error) {
  SocketPair sockets;
  const Log log;
  ClientConnections connections(1, 1);
  const StopConnections cleanup{connections, {sockets.Peer()}};
  const int client = sockets.Client();
  Expect(connections.Start(client, "192.0.2.1",
                           [&error](ClientConnections::Connection&) { throw error; }),
         "the connection does not start");
  sockets.ReleaseClient();
  connections.Stop(std::chrono::seconds(5));
  char byte = 0;
  Expect(fcntl(client, F_GETFD) == -1, "the handle of the client stays open");
  Expect(recv(sockets.Peer(), &byte, 1, MSG_DONTWAIT) == 0, "the connection stays open");
  Expect(log.Text().starts_with("controller_connection_failure error_type=") &&
             !log.Text().contains("value of the request"),
         "wrong log: " + log.Text());
}

void TestPendingLimits() {
  SocketPair first;
  SocketPair same_peer;
  SocketPair other_peer;
  SocketPair beyond_global_limit;
  std::promise<void> marked;
  auto marked_request = marked.get_future();
  ClientConnections connections(3, 1);
  const StopConnections cleanup{
      connections, {first.Peer(), same_peer.Peer(), other_peer.Peer(), beyond_global_limit.Peer()}};

  const auto start = [&](SocketPair& sockets, const std::string& peer,
                         std::promise<void>* request_read = nullptr) {
    const int client = sockets.Client();
    const bool started = connections.Start(
        client, peer, [&connections, client, request_read](ClientConnections::Connection& work) {
          char byte = 0;
          if (read(client, &byte, 1) == 1) {
            connections.MarkRequested(work);
            if (request_read != nullptr) {
              request_read->set_value();
            }
            // Keep the active request open until the test closes the socket.
            (void)read(client, &byte, 1);
          }
          close(client);
        });
    if (started) sockets.ReleaseClient();
    return started;
  };

  Expect(start(first, "192.0.2.1", &marked), "the first incomplete request should start");
  Expect(!start(same_peer, "192.0.2.1"), "one peer must not exceed its incomplete-request quota");
  Expect(fcntl(same_peer.Client(), F_GETFD) != -1,
         "a socket rejected for the peer limit must remain open for the caller");
  Expect(start(other_peer, "192.0.2.2"), "another peer should have a separate quota");

  const char byte = 'x';
  Expect(send(first.Peer(), &byte, 1, MSG_NOSIGNAL) == 1,
         "the test must signal that the first worker read a complete request");
  Expect(marked_request.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
         "the worker did not mark the first request complete");
  Expect(start(same_peer, "192.0.2.1"),
         "marking a request complete must release its peer quota while its work stays active");

  Expect(!start(beyond_global_limit, "192.0.2.3"),
         "the global limit must include active connections with complete requests");
  Expect(fcntl(beyond_global_limit.Client(), F_GETFD) != -1,
         "a socket rejected for the global limit must remain open for the caller");
}

// Only an error of the listening socket itself ends the server.
void TestAcceptErrors() {
  for (const int error : {EMFILE, ENFILE, ENOBUFS, ENOMEM, ECONNABORTED, EPROTO, EPERM, ENETDOWN,
                          EHOSTUNREACH, ETIMEDOUT}) {
    errno = error;
    Expect(!naim::platform::LastAcceptErrorWasPermanent(),
           "the server ends for the error " + std::to_string(error));
  }
  for (const int error : {EBADF, EINVAL, ENOTSOCK, EFAULT}) {
    errno = error;
    Expect(naim::platform::LastAcceptErrorWasPermanent(),
           "the server goes on after the error " + std::to_string(error));
  }
}

}  // namespace

int client_connections_tests() {
  TestAcceptErrors();
  TestFailedWork(std::runtime_error("value of the request"));
  TestFailedWork(std::string("value of the request"));
  TestPendingLimits();
  std::cout << "client connections tests passed\n";
  return 0;
}
