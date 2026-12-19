#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "naim/api/http/client_connections.h"
#include "naim/core/platform_compat.h"

namespace {

using naim::controller::ClientConnections;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("client_connections_tests: " + message);
  }
}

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
  std::array<int, 2> sockets{};
  Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets.data()) == 0, "no sockets");
  const Log log;
  ClientConnections connections(1);
  Expect(connections.Start(sockets[0], [&error](ClientConnections::Connection&) { throw error; }),
         "the connection does not start");
  connections.Stop(std::chrono::seconds(5));
  char byte = 0;
  Expect(read(sockets[1], &byte, 1) == 0, "the connection stays open");
  Expect(fcntl(sockets[0], F_GETFD) == -1, "the handle of the client stays open");
  Expect(log.Text().starts_with("controller_connection_failure error_type=") &&
             !log.Text().contains("value of the request"),
         "wrong log: " + log.Text());
  close(sockets[1]);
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
  std::cout << "client connections tests passed\n";
  return 0;
}
